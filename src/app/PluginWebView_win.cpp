// PluginWebView on Windows: host.webview in a WebView2 window (app/PluginWebView.h).
//
// - Profile: a WebView2 user data folder of the plugin's own, <plugins>/<id>/webview, with the app's proxy
//   (core/Proxy's browser arguments, as the sign-in window), and Chromium's occlusion tracking and background
//   throttling turned off in that browser, so an unseen view's timers run at full speed (the same arguments for every
//   view of the profile: WebView2 refuses others while its browser still runs).
// - The bridge: AddScriptToExecuteOnDocumentCreated (WebViewRequest::bridgeScript; it checks the top frame and the
//   page's host itself) posting with window.chrome.webview.postMessage. The page is navigated only once that call has
//   answered, so the script is there for the very first document. WebMessageReceived (top document only) gives the
//   sender's URL to the session.
// - Navigation: NavigationStarting (redirects too) and new-window requests go through the session: done_url_prefix
//   cancels and ends the view, other schemes than http(s) / about / data / blob are cancelled. Pop-ups load in the
//   same view.
// - user_agent: ICoreWebView2Settings2. viewport: the client area in CSS pixels. Visible: x the window's DPI scale.
//   Hidden: a raster scale of 1, so the page sees exactly the viewport.
// - Hidden: a layered tool window at alpha 0, click-through (WS_EX_TRANSPARENT), never activated (WS_EX_NOACTIVATE,
//   shown with SW_SHOWNOACTIVATE), not in the taskbar.
#include "app/PluginWebView.h"

#include "core/Dispatcher.h"
#include "core/Log.h"
#include "core/Proxy.h"
#include "core/Utf.h"

#include <windows.h>
#include <dwmapi.h>
#pragma comment(lib, "dwmapi.lib")
#include <wrl.h>
// <wrl.h> must precede <WebView2.h>
#include <WebView2.h>
#include <WebView2EnvironmentOptions.h>

#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>

namespace st::app {
namespace {

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using plugins::WebViewRequest;
using plugins::WebViewSession;

constexpr wchar_t kClassName[] = L"ShadeTubePluginWebView";
constexpr wchar_t kDataClassName[] = L"ShadeTubePluginWebViewData";
constexpr const char* kTransport =
    "window.chrome && window.chrome.webview && typeof window.chrome.webview.postMessage === \"function\""
    " ? (function (w) { return function (s) { w.postMessage(s); }; })(window.chrome.webview) : null";

std::string takeUtf8(LPWSTR s) {
    if (!s) return {};
    std::string out = toUtf8(s);
    CoTaskMemFree(s);
    return out;
}

std::string hex(HRESULT hr) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "0x%08lx", static_cast<unsigned long>(hr));
    return buf;
}

ATOM registerClass(const wchar_t* name, WNDPROC proc) {
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = name;
    wc.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
    return RegisterClassExW(&wc);
}

std::function<PluginWebViewFrame()>& frameStyle() {
    static std::function<PluginWebViewFrame()> f;
    return f;
}

// The login window in the app's theme (setPluginWebViewFrame): a dark title bar and frame and the app's background
// behind the page while it loads, instead of a white strip next to the dark main window.
void applyFrame(HWND h) {
    if (!frameStyle()) return;
    const PluginWebViewFrame f = frameStyle()();
    const BOOL dark = f.dark ? TRUE : FALSE;
    DwmSetWindowAttribute(h, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark);
    const COLORREF color = RGB((f.rgb >> 16) & 0xFF, (f.rgb >> 8) & 0xFF, f.rgb & 0xFF);
    DwmSetWindowAttribute(h, DWMWA_BORDER_COLOR, &color, sizeof color);   // Windows 11; ignored before
    DwmSetWindowAttribute(h, DWMWA_CAPTION_COLOR, &color, sizeof color);
    static HBRUSH brush = nullptr;
    static COLORREF brushColor = 0;
    if (!brush || brushColor != color) {
        if (brush) DeleteObject(brush);
        brush = CreateSolidBrush(color);
        brushColor = color;
    }
    SetClassLongPtrW(h, GCLP_HBRBACKGROUND, reinterpret_cast<LONG_PTR>(brush));
}

// The browser arguments of a plugin's profile: the app's proxy, and no occlusion tracking / background throttling (an
// unseen view would otherwise count as occluded and slow down). The same for every view and clearSession: a profile's
// browser process outlives its last window for a moment, and WebView2 refuses another environment on the same folder
// with other arguments while it runs (ERROR_INVALID_STATE).
ComPtr<CoreWebView2EnvironmentOptions> environmentOptions() {
    std::wstring args = proxy::browserArguments();
    if (!args.empty()) args += L" ";
    args += L"--disable-features=CalculateNativeWinOcclusion --disable-background-timer-throttling "
            L"--disable-renderer-backgrounding --disable-backgrounding-occluded-windows";
    auto options = Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>();
    if (options) options->put_AdditionalBrowserArguments(args.c_str());
    return options;
}

// One open view. Self-owning: the session's closer tears it down and frees it. `alive_` tells WebView2 callbacks that
// are still on their way after the teardown that the view is gone.
class View {
public:
    static void open(HWND parent, std::shared_ptr<WebViewSession> session) {
        auto* self = new View(parent, std::move(session));
        if (!self->createWindow()) {
            self->session_->onFailure("failed", "webview: the window could not be created");
            self->teardown();
            return;
        }
        self->createWebView();
    }

private:
    View(HWND parent, std::shared_ptr<WebViewSession> session) : parent_(parent), session_(std::move(session)) {}

    const WebViewRequest& request() const { return session_->request(); }
    bool hidden() const { return !request().options.visible; }

    bool createWindow() {
        static const ATOM atom = registerClass(kClassName, &View::wndProc);
        if (!atom) return false;
        const plugins::WebViewOptions& o = request().options;
        const std::wstring title = toWide(request().title);
        if (hidden()) {
            // Raster scale 1 (onController): the client area is the viewport in CSS pixels. On the primary monitor's
            // work area, where nothing of it is seen or clicked.
            RECT work{};
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
            hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, kClassName,
                                    title.c_str(), WS_POPUP, work.left, work.top, o.viewportWidth ? o.viewportWidth : 1024,
                                    o.viewportHeight ? o.viewportHeight : 768, nullptr, nullptr, GetModuleHandleW(nullptr), this);
            if (!hwnd_) return false;
            SetLayeredWindowAttributes(hwnd_, 0, 0, LWA_ALPHA);
            ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        } else {
            RECT pr{};
            if (!parent_ || !GetWindowRect(parent_, &pr)) SystemParametersInfoW(SPI_GETWORKAREA, 0, &pr, 0);
            const POINT center{(pr.left + pr.right) / 2, (pr.top + pr.bottom) / 2};
            const UINT dpi = GetDpiForWindow(parent_ ? parent_ : GetDesktopWindow());
            const double scale = (dpi ? dpi : 96) / 96.0;
            RECT wr{0, 0, static_cast<LONG>((o.viewportWidth ? o.viewportWidth : 520) * scale),
                    static_cast<LONG>((o.viewportHeight ? o.viewportHeight : 760) * scale)};
            AdjustWindowRectExForDpi(&wr, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi ? dpi : 96);
            const int w = wr.right - wr.left, h = wr.bottom - wr.top;
            hwnd_ = CreateWindowExW(0, kClassName, title.c_str(), WS_OVERLAPPEDWINDOW, center.x - w / 2, center.y - h / 2, w, h,
                                    parent_, nullptr, GetModuleHandleW(nullptr), this);
            if (!hwnd_) return false;
            applyFrame(hwnd_);
            if (parent_) EnableWindow(parent_, FALSE);   // modal
            ShowWindow(hwnd_, SW_SHOW);
            UpdateWindow(hwnd_);
        }
        session_->setCloser([this] { teardown(); });
        return true;
    }

    void createWebView() {
        std::error_code ec;
        std::filesystem::create_directories(request().profileDir, ec);
        auto options = environmentOptions();
        std::weak_ptr<bool> alive = alive_;
        const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
            nullptr, request().profileDir.wstring().c_str(), options.Get(),
            Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
                [this, alive](HRESULT r, ICoreWebView2Environment* env) -> HRESULT {
                    if (alive.expired()) return S_OK;
                    if (FAILED(r) || !env) {
                        // ERROR_INVALID_STATE: this profile's browser still runs with other arguments (the proxy
                        // setting changed); it ends with its last window.
                        session_->onFailure("failed", "webview: WebView2 did not start (" + hex(r) + ")");
                        return S_OK;
                    }
                    env->CreateCoreWebView2Controller(
                        hwnd_, Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                                   [this, alive](HRESULT r2, ICoreWebView2Controller* controller) -> HRESULT {
                                       if (alive.expired()) {
                                           if (controller) controller->Close();
                                           return S_OK;
                                       }
                                       onController(r2, controller);
                                       return S_OK;
                                   })
                                   .Get());
                    return S_OK;
                })
                .Get());
        if (FAILED(hr))
            session_->onFailure("unsupported_platform", "webview: the WebView2 Runtime is not installed (" + hex(hr) + ")");
    }

    void onController(HRESULT r, ICoreWebView2Controller* controller) {
        if (FAILED(r) || !controller) {
            session_->onFailure("failed", "webview: WebView2 did not start (" + hex(r) + ")");
            return;
        }
        controller_ = controller;
        if (hidden()) {
            ComPtr<ICoreWebView2Controller3> c3;
            if (SUCCEEDED(controller_.As(&c3)) && c3) {
                c3->put_ShouldDetectMonitorScaleChanges(FALSE);
                c3->put_RasterizationScale(1.0);
            }
        }
        resize();
        controller_->put_IsVisible(TRUE);
        controller_->get_CoreWebView2(&webview_);
        if (!webview_) {
            session_->onFailure("failed", "webview: WebView2 gave no view");
            return;
        }
        ComPtr<ICoreWebView2Settings> settings;
        webview_->get_Settings(&settings);
        if (settings) {
            settings->put_AreDevToolsEnabled(FALSE);
            settings->put_IsStatusBarEnabled(FALSE);
            if (!request().options.userAgent.empty()) {
                ComPtr<ICoreWebView2Settings2> s2;
                if (FAILED(settings.As(&s2)) || !s2 || FAILED(s2->put_UserAgent(toWide(request().options.userAgent).c_str()))) {
                    session_->onFailure("failed", "webview: this WebView2 Runtime can't set user_agent; update it");
                    return;
                }
            }
        }
        EventRegistrationToken token{};
        webview_->add_NavigationStarting(
            Callback<ICoreWebView2NavigationStartingEventHandler>(
                [this](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                    LPWSTR uri = nullptr;
                    args->get_Uri(&uri);
                    if (session_->onNavigation(takeUtf8(uri))) args->put_Cancel(TRUE);
                    return S_OK;
                })
                .Get(),
            &token);
        webview_->add_NewWindowRequested(
            Callback<ICoreWebView2NewWindowRequestedEventHandler>(
                [this](ICoreWebView2* sender, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
                    LPWSTR uri = nullptr;
                    args->get_Uri(&uri);
                    args->put_Handled(TRUE);   // no second window: the pop-up loads here
                    const std::string u = takeUtf8(uri);
                    if (!u.empty()) sender->Navigate(toWide(u).c_str());
                    return S_OK;
                })
                .Get(),
            &token);
        webview_->add_SourceChanged(Callback<ICoreWebView2SourceChangedEventHandler>(
                                        [this](ICoreWebView2* sender, ICoreWebView2SourceChangedEventArgs*) -> HRESULT {
                                            LPWSTR uri = nullptr;
                                            sender->get_Source(&uri);
                                            session_->onUrl(takeUtf8(uri));
                                            return S_OK;
                                        })
                                        .Get(),
                                    &token);
        webview_->add_NavigationCompleted(
            Callback<ICoreWebView2NavigationCompletedEventHandler>(
                [this](ICoreWebView2* sender, ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                    BOOL ok = TRUE;
                    args->get_IsSuccess(&ok);
                    COREWEBVIEW2_WEB_ERROR_STATUS status = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
                    args->get_WebErrorStatus(&status);
                    if (!ok && status != COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED) {
                        LPWSTR uri = nullptr;
                        sender->get_Source(&uri);
                        session_->onLoadFailed(takeUtf8(uri), "WebView2 error " + std::to_string(static_cast<int>(status)));
                    }
                    return S_OK;
                })
                .Get(),
            &token);
        webview_->add_WebMessageReceived(
            Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                [this](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                    LPWSTR source = nullptr, message = nullptr;
                    args->get_Source(&source);
                    const std::string from = takeUtf8(source);
                    if (FAILED(args->TryGetWebMessageAsString(&message)) || !message) return S_OK;
                    // The top document's messages only (a frame's go to ICoreWebView2Frame, which we never listen to).
                    session_->onBridgeMessage(takeUtf8(message), from, true);
                    return S_OK;
                })
                .Get(),
            &token);
        webview_->add_ProcessFailed(Callback<ICoreWebView2ProcessFailedEventHandler>(
                                        [this](ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs*) -> HRESULT {
                                            session_->onFailure("failed", "webview: the page's process stopped");
                                            return S_OK;
                                        })
                                        .Get(),
                                    &token);
        // The bridge (and preload_js) first; the page only once WebView2 has taken the script.
        std::weak_ptr<bool> alive = alive_;
        const std::string script = request().bridgeScript(kTransport);
        const HRESULT hr = webview_->AddScriptToExecuteOnDocumentCreated(
            toWide(script).c_str(),
            Callback<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>(
                [this, alive](HRESULT r, LPCWSTR) -> HRESULT {
                    if (alive.expired() || !webview_) return S_OK;
                    if (FAILED(r)) {
                        session_->onFailure("document_start_unsupported", "webview: WebView2 did not take the page script (" + hex(r) + ")");
                        return S_OK;
                    }
                    webview_->Navigate(toWide(request().options.url).c_str());
                    return S_OK;
                })
                .Get());
        if (FAILED(hr)) session_->onFailure("document_start_unsupported", "webview: WebView2 did not take the page script (" + hex(hr) + ")");
    }

    void resize() {
        if (!controller_ || !hwnd_) return;
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        controller_->put_Bounds(rc);
    }

    // The UI thread, a turn of its own (the session posts the closer): closing the controller inside one of its own
    // event handlers makes WebView2 fault.
    void teardown() {
        alive_.reset();
        if (parent_ && !hidden()) {
            EnableWindow(parent_, TRUE);
            SetForegroundWindow(parent_);
        }
        if (controller_) controller_->Close();
        controller_.Reset();
        webview_.Reset();
        if (hwnd_) {
            SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
        auto session = std::move(session_);
        delete this;
        session->onClosed();
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        auto* self = reinterpret_cast<View*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self) {
            switch (msg) {
            case WM_SIZE:
                self->resize();
                return 0;
            case WM_MOUSEACTIVATE:
                if (self->hidden()) return MA_NOACTIVATE;
                break;
            case WM_CLOSE:
                self->session_->onClosedByUser();   // the closer destroys the window
                return 0;
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    HWND parent_ = nullptr;
    std::shared_ptr<WebViewSession> session_;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    HWND hwnd_ = nullptr;
    ComPtr<ICoreWebView2Controller> controller_;
    ComPtr<ICoreWebView2> webview_;
};

// clearSession: a WebView2 of the profile on a window never shown, ClearBrowsingDataAll, then gone.
class Clearer {
public:
    static void run(const WebViewRequest& r, std::function<void(std::string)> done) {
        static const ATOM atom = registerClass(kDataClassName, &DefWindowProcW);
        std::error_code ec;
        if (!std::filesystem::exists(r.profileDir, ec)) return done("");
        if (!atom) return done("the window could not be created");
        auto* self = new Clearer(std::move(done));
        self->hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW, kDataClassName, L"", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr,
                                      GetModuleHandleW(nullptr), nullptr);
        if (!self->hwnd_) return self->finish("the window could not be created");
        auto options = environmentOptions();
        const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
            nullptr, r.profileDir.wstring().c_str(), options.Get(),
            Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
                [self](HRESULT er, ICoreWebView2Environment* env) -> HRESULT {
                    if (FAILED(er) || !env) {
                        self->finish("WebView2 did not start (" + hex(er) + ")");
                        return S_OK;
                    }
                    env->CreateCoreWebView2Controller(
                        self->hwnd_, Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                                         [self](HRESULT cr, ICoreWebView2Controller* c) -> HRESULT {
                                             self->onController(cr, c);
                                             return S_OK;
                                         })
                                         .Get());
                    return S_OK;
                })
                .Get());
        if (FAILED(hr)) self->finish("the WebView2 Runtime is not installed (" + hex(hr) + ")");
    }

private:
    explicit Clearer(std::function<void(std::string)> done) : done_(std::move(done)) {}

    void onController(HRESULT r, ICoreWebView2Controller* c) {
        if (FAILED(r) || !c) return finish("WebView2 did not start (" + hex(r) + ")");
        controller_ = c;
        ComPtr<ICoreWebView2> webview;
        controller_->get_CoreWebView2(&webview);
        ComPtr<ICoreWebView2_13> wv13;
        ComPtr<ICoreWebView2Profile> profile;
        ComPtr<ICoreWebView2Profile2> profile2;
        if (!webview || FAILED(webview.As(&wv13)) || !wv13 || FAILED(wv13->get_Profile(&profile)) || !profile ||
            FAILED(profile.As(&profile2)) || !profile2)
            return finish("this WebView2 Runtime can't clear browsing data; update it");
        const HRESULT hr = profile2->ClearBrowsingDataAll(Callback<ICoreWebView2ClearBrowsingDataCompletedHandler>(
                                                              [this](HRESULT cr) -> HRESULT {
                                                                  finish(FAILED(cr) ? "clearing failed (" + hex(cr) + ")" : "");
                                                                  return S_OK;
                                                              })
                                                              .Get());
        if (FAILED(hr)) finish("clearing failed (" + hex(hr) + ")");
    }

    // Outside WebView2's handler: the controller is closed on a turn of its own.
    void finish(std::string error) {
        if (finished_) return;
        finished_ = true;
        auto done = std::move(done_);
        done(std::move(error));
        auto* self = this;
        Dispatcher::post([self] {
            if (self->controller_) self->controller_->Close();
            self->controller_.Reset();
            if (self->hwnd_) DestroyWindow(self->hwnd_);
            delete self;
        });
    }

    std::function<void(std::string)> done_;
    HWND hwnd_ = nullptr;
    ComPtr<ICoreWebView2Controller> controller_;
    bool finished_ = false;
};

class Backend : public plugins::WebViewBackend {
public:
    explicit Backend(std::function<void*()> parent) : parent_(std::move(parent)) {}
    void open(std::shared_ptr<WebViewSession> session) override {
        View::open(parent_ ? static_cast<HWND>(parent_()) : nullptr, std::move(session));
    }
    void clearSession(const WebViewRequest& r, std::function<void(std::string)> done) override { Clearer::run(r, std::move(done)); }

private:
    std::function<void*()> parent_;
};

} // namespace

void setPluginWebViewFrame(std::function<PluginWebViewFrame()> frame) { frameStyle() = std::move(frame); }

std::shared_ptr<plugins::WebViewBackend> makePluginWebView(std::function<void*()> parentWindow) {
    return std::make_shared<Backend>(std::move(parentWindow));
}

} // namespace st::app
