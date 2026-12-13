// pluginwebview_test - host.webview in the platform's browser view (app/PluginWebView_linux.cpp: WebKitGTK;
// app/PluginWebView_win.cpp: WebView2), driven by a plugin through the QuickJS runtime, against pages of a server on
// 127.0.0.1 (the plugin's allowed_domains: "localhost"; 127.0.0.1 stands for another site). Checks:
//   1. a hidden view: user_agent and viewport applied (navigator.userAgent, innerWidth / innerHeight), the page not
//      hidden, preload_js ran before the page's own script, postMessage() kept, resolve() ends it, the window is gone;
//   2. done_url_prefix: the page's redirect to it ends the view and the URL is never requested;
//   3. a message posted to the platform channel without the bridge's nonce is dropped; reject() gives "rejected";
//   4. a page of another site (127.0.0.1) opens inside the view (no block), has no bridge, and the way back works;
//   5. cookies and localStorage persist between views of a plugin, another plugin does not see them, clearSession()
//      removes them;
//   6. a hidden view that never answers: "timeout", window gone; while open it is transparent and the viewport's size;
//   7. closing a visible view: closedBy "user".
// Needs a display (Linux: Wayland / X11, xvfb-run; Windows: a desktop session and the WebView2 Runtime). Exit codes:
// 0 ok, 1 no display / setup failed, 3 a check failed.
#include "../TestSocket.h"   // before anything that may include <windows.h>
#include "app/PluginWebView.h"
#include "core/Dispatcher.h"
#include "core/Log.h"
#include "plugins/Host.h"
#include "plugins/Runtime.h"
#include "plugins/Store.h"
#include "plugins/WebView.h"

#include "../common/TestPlatform.h"

#ifdef _WIN32
#include <objbase.h>
#else
#include <gtk/gtk.h>
#include <webkit/webkit.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

using namespace st;
using namespace st::plugins;
using namespace std::chrono_literals;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

void writeFile(const fs::path& file, const std::string& data) {
    fs::create_directories(file.parent_path());
    std::ofstream f(file, std::ios::binary | std::ios::trunc);
    f.write(data.data(), static_cast<std::streamsize>(data.size()));
}

// One request per connection. Every page is HTML; `hits` counts the paths asked for.
class Server {
public:
    Server() {
        WSADATA w;
        WSAStartup(MAKEWORD(2, 2), &w);
        listen_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bind(listen_, reinterpret_cast<sockaddr*>(&a), sizeof a);
        listen(listen_, 16);
        socklen_type len = sizeof a;
        getsockname(listen_, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
        thread_ = std::thread([this] { loop(); });
    }
    ~Server() {
        stop_ = true;
        closesocket(listen_);
        thread_.join();
    }
    int port = 0;
    std::string url(const std::string& path, const std::string& host = "localhost") const {
        return "http://" + host + ":" + std::to_string(port) + path;
    }
    int hits(const std::string& path) {
        std::lock_guard lock(mutex_);
        return hits_[path];
    }

private:
    std::string page(const std::string& path) const {
        const std::string other = url("/third", "127.0.0.1");
        const std::string back = url("/back", "localhost");
        if (path == "/page")
            return R"(<title>page</title><script>
window.__early = typeof window.__preloadMark;
addEventListener("load", () => setTimeout(() =>
  window.__shadetubeBridge.resolve(JSON.stringify({ early: window.__early, title: document.title })), 50));
</script>page)";
        if (path == "/redirect") return R"(<script>location.href = "/done?code=42";</script>)";
        if (path == "/forge")
            return R"(<script>
try { window.webkit.messageHandlers.shadetube.postMessage(JSON.stringify({ n: "forged", t: "resolve", v: "1" })); } catch (e) {}
try { window.chrome.webview.postMessage(JSON.stringify({ n: "forged", t: "resolve", v: "1" })); } catch (e) {}
setTimeout(() => window.__shadetubeBridge.reject("after the forgery"), 400);
</script>)";
        if (path == "/away") return "<script>setTimeout(() => location.href = \"" + other + "\", 100);</script>";
        if (path == "/third")
            return "<script>const has = typeof window.__shadetubeBridge;\n"
                   "setTimeout(() => location.href = \"" + back + "?bridge=\" + has, 100);</script>";
        if (path.rfind("/back", 0) == 0)
            return R"(<script>window.__shadetubeBridge.resolve(JSON.stringify(location.search));</script>)";
        if (path == "/setstore")
            return R"(<script>
document.cookie = "a=1; max-age=3600; path=/";
localStorage.setItem("k", "v");
window.__shadetubeBridge.resolve("stored");
</script>)";
        if (path == "/readstore")
            return R"(<script>
window.__shadetubeBridge.resolve(JSON.stringify({ cookie: document.cookie, ls: localStorage.getItem("k") }));
</script>)";
        return "<title>never</title>nothing here";
    }
    void loop() {
        while (!stop_) {
            SOCKET c = accept(listen_, nullptr, nullptr);
            if (c == INVALID_SOCKET) break;
            setRecvTimeout(c, 5000);
            std::string req;
            char buf[4096];
            while (req.find("\r\n\r\n") == std::string::npos) {
                const int n = recv(c, buf, sizeof buf, 0);
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
            }
            const size_t sp = req.find(' ');
            std::string path = sp == std::string::npos ? "/" : req.substr(sp + 1, req.find(' ', sp + 1) - sp - 1);
            const std::string bare = path.substr(0, path.find('?'));
            {
                std::lock_guard lock(mutex_);
                ++hits_[bare];
            }
            const std::string body = "<!doctype html><html><head><meta charset=\"utf-8\"></head><body>" + page(path) +
                                     "</body></html>";
            const std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\n"
                                     "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            send(c, resp.data(), static_cast<int>(resp.size()), 0);
            closesocket(c);
        }
    }
    SOCKET listen_ = INVALID_SOCKET;
    std::atomic<bool> stop_{false};
    std::thread thread_;
    std::mutex mutex_;
    std::map<std::string, int> hits_;
};

// ---- the platform's view window ----

#ifdef _WIN32
HWND viewWindow() { return FindWindowW(L"ShadeTubePluginWebView", nullptr); }
bool viewOpen() { return viewWindow() != nullptr; }
void closeView() {
    if (HWND w = viewWindow()) PostMessageW(w, WM_CLOSE, 0, 0);
}
// Hidden: layered, fully transparent, takes no input or activation; its client area is the viewport (raster scale 1).
bool hiddenLooksRight(int width, int height) {
    HWND w = viewWindow();
    if (!w) return false;
    const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
    BYTE alpha = 255;
    DWORD flags = 0;
    GetLayeredWindowAttributes(w, nullptr, &alpha, &flags);
    RECT rc{};
    GetClientRect(w, &rc);
    return (ex & WS_EX_LAYERED) && (ex & WS_EX_TRANSPARENT) && (ex & WS_EX_NOACTIVATE) && (flags & LWA_ALPHA) &&
           alpha == 0 && rc.right == width && rc.bottom == height && GetForegroundWindow() != w;
}
#else
GtkWindow* viewWindow() {
    GListModel* tops = gtk_window_get_toplevels();
    GtkWindow* found = nullptr;
    for (guint i = 0; i < g_list_model_get_n_items(tops) && !found; ++i) {
        auto* w = static_cast<GtkWindow*>(g_list_model_get_item(tops, i));
        if (gtk_widget_get_visible(GTK_WIDGET(w)) && WEBKIT_IS_WEB_VIEW(gtk_window_get_child(w))) found = w;
        g_object_unref(w);
    }
    return found;
}
bool viewOpen() { return viewWindow() != nullptr; }
void closeView() {
    if (GtkWindow* w = viewWindow()) gtk_window_close(w);
}
// Hidden: opacity 0, takes no pointer input, the view is the viewport's size.
bool hiddenLooksRight(int width, int height) {
    GtkWindow* w = viewWindow();
    if (!w) return false;
    GtkWidget* view = gtk_window_get_child(w);
    return gtk_widget_get_opacity(GTK_WIDGET(w)) == 0.0 && !gtk_widget_get_can_target(GTK_WIDGET(w)) &&
           !gtk_window_get_decorated(w) && gtk_widget_get_width(view) == width && gtk_widget_get_height(view) == height;
}
#endif

bool pumpUntil(const std::function<bool()>& cond, std::chrono::milliseconds limit) {
    Dispatcher::pump(limit, cond);
    return cond();
}

// Runs the plugin's open(options) on a thread of its own while this (the UI) thread runs the views; `during` is
// called on this thread while the call runs, until it returns true.
json run(Runtime& rt, const json& options, const std::function<bool()>& during = {}) {
    std::atomic<bool> done{false};
    json result;
    std::thread t([&] {
        try {
            result = rt.call("open", json::array({options}), std::chrono::seconds(60));
        } catch (const std::exception& e) {
            result = {{"code", "call failed"}, {"message", e.what()}};
        }
        done = true;
    });
    bool duringDone = !during;
    pumpUntil([&] {
        if (!duringDone) duringDone = during();
        return done.load();
    }, 70s);
    t.join();
    return result;
}

json clear(Runtime& rt) {
    std::atomic<bool> done{false};
    json result;
    std::thread t([&] {
        result = rt.call("clear");
        done = true;
    });
    pumpUntil([&] { return done.load(); }, 40s);
    t.join();
    return result;
}

const char* kPlugin = R"JS(
export default {
  async open(options) {
    try { return await host.webview.open(options); } catch (e) { return { code: e.code, message: e.message }; }
  },
  async clear() { try { await host.webview.clearSession(); return "ok"; } catch (e) { return e.code + ": " + e.message; } },
};
)JS";

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const fs::path dir = fs::temp_directory_path() / ("shadetube-pluginwebview-test-" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    SetEnvironmentVariableW(L"SHADETUBE_DATA_DIR", dir.wstring().c_str());
#ifdef _WIN32
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
#else
    if (!gtk_init_check()) {
        std::printf("no display\n");
        return 1;
    }
#endif
    log::init();
    Dispatcher::init();
    setWebViewBackend(app::makePluginWebView([] { return static_cast<void*>(nullptr); }));
    Server server;

    Store store(dir / "plugins");
    auto install = [&](const std::string& id) {
        const fs::path src = dir / ("src-" + id);
        writeFile(src / "manifest.json", json({{"id", id},
                                               {"name", "Test " + id},
                                               {"version", "1.0.0"},
                                               {"api_version", 1},
                                               {"entry", "main.js"},
                                               {"capabilities", {"library.sync"}},
                                               {"permissions", {{"allowed_domains", {"localhost"}}, {"webview", true}}}})
                                             .dump());
        writeFile(src / "main.js", kPlugin);
        return store.install(src);
    };
    HostOptions options;
    options.allowLocal = true;   // http://localhost
    auto host = std::make_shared<Host>(store, install("viewer"), nullptr, options);
    Runtime rt(host, store.entrySource("viewer"));
    const std::string ua = "Mozilla/5.0 (Linux; Android 14; Pixel 8) ShadeTubePluginTest/1";

    std::printf("1. hidden view, user agent, viewport, preload_js:\n");
    {
        const std::string preload = R"(window.__preloadMark = 1;
addEventListener("load", () => window.__shadetubeBridge.postMessage(JSON.stringify({
  ua: navigator.userAgent, w: innerWidth, h: innerHeight, hidden: document.hidden })));)";
        const json r = run(rt, {{"url", server.url("/page")},
                                {"visible", false},
                                {"user_agent", ua},
                                {"viewport", {{"width", 412}, {"height", 915}}},
                                {"preload_js", preload}});
        check(r.value("closedBy", "") == "resolve", "resolved: " + r.dump().substr(0, 300));
        check(r.contains("result") && r["result"].value("early", "") == "number", "preload_js ran before the page's script");
        check(r.contains("result") && r["result"].value("title", "") == "page", "the page's title");
        check(r.value("finalUrl", "") == server.url("/page"), "finalUrl: the page");
        json m;
        if (r.contains("messages") && r["messages"].size() == 1) m = json::parse(r["messages"][0].get<std::string>(), nullptr, false);
        check(m.is_object() && m.value("ua", "") == ua, "user_agent applied");
        check(m.is_object() && m.value("w", 0) == 412 && m.value("h", 0) == 915,
              "viewport 412x915 (the page saw " + (m.is_object() ? std::to_string(m.value("w", 0)) + "x" + std::to_string(m.value("h", 0)) : "-") + ")");
        check(m.is_object() && m.value("hidden", true) == false, "the hidden view's page is not document.hidden");
        check(pumpUntil([] { return !viewOpen(); }, 5s), "window gone");
        check(fs::exists(dir / "plugins" / "viewer" / "webview"), "profile in the plugin's folder");
    }

    std::printf("2. done_url_prefix:\n");
    {
        const json r = run(rt, {{"url", server.url("/redirect")}, {"done_url_prefix", server.url("/done")}, {"visible", false}});
        check(r.value("closedBy", "") == "done_url", "closedBy done_url: " + r.dump().substr(0, 200));
        check(r.value("finalUrl", "") == server.url("/done?code=42"), "finalUrl: the done URL with its query");
        check(server.hits("/done") == 0, "the done URL was never requested");
    }

    std::printf("3. a forged message, reject():\n");
    {
        const json r = run(rt, {{"url", server.url("/forge")}, {"visible", false}});
        check(r.value("code", "") == "rejected" && r.value("message", "").find("after the forgery") != std::string::npos,
              "the message without the nonce was dropped, reject() arrived: " + r.dump().substr(0, 200));
    }

    std::printf("4. another site inside the view:\n");
    {
        const json r = run(rt, {{"url", server.url("/away")}, {"visible", false}});
        check(server.hits("/third") >= 1, "the page of another site loaded (not blocked)");
        check(r.value("closedBy", "") == "resolve" && r.value("result", json()) == "?bridge=undefined",
              "no bridge on the other site; back on localhost it resolved: " + r.dump().substr(0, 200));
    }

    std::printf("5. cookies and storage:\n");
    {
        check(run(rt, {{"url", server.url("/setstore")}, {"visible", false}}).value("result", json()) == "stored", "stored");
        json r = run(rt, {{"url", server.url("/readstore")}, {"visible", false}});
        check(r.contains("result") && r["result"].value("cookie", "") == "a=1" && r["result"].value("ls", "") == "v",
              "a second view sees the cookie and localStorage: " + r.dump().substr(0, 200));
        auto otherHost = std::make_shared<Host>(store, install("other"), nullptr, options);
        Runtime other(otherHost, store.entrySource("other"));
        r = run(other, {{"url", server.url("/readstore")}, {"visible", false}});
        check(r.contains("result") && r["result"].value("cookie", "x") == "" && r["result"]["ls"].is_null(),
              "another plugin does not: " + r.dump().substr(0, 200));
        check(clear(rt) == "ok", "clearSession");
        r = run(rt, {{"url", server.url("/readstore")}, {"visible", false}});
        check(r.contains("result") && r["result"].value("cookie", "x") == "" && r["result"]["ls"].is_null(),
              "gone after clearSession: " + r.dump().substr(0, 200));
    }

    std::printf("6. a hidden view that never answers:\n");
    {
        bool looked = false;
        const auto t0 = std::chrono::steady_clock::now();
        const json r = run(rt, {{"url", server.url("/never")}, {"visible", false}, {"timeout_ms", 4000},
                                {"viewport", {{"width", 412}, {"height", 915}}}},
                           [&] {
                               if (server.hits("/never") == 0 || !viewOpen()) return false;
                               looked = hiddenLooksRight(412, 915);
                               return looked;
                           });
        check(looked, "while open: transparent, takes no input, the viewport's size");
        check(r.value("code", "") == "timeout", "timeout: " + r.dump().substr(0, 200));
        check(std::chrono::steady_clock::now() - t0 < 20s, "within the timeout");
        check(pumpUntil([] { return !viewOpen(); }, 5s), "window gone");
    }

    std::printf("7. closing a visible view:\n");
    {
        bool closed = false;
        const int before = server.hits("/never");
        const json r = run(rt, {{"url", server.url("/never")}}, [&] {
            if (server.hits("/never") <= before || !viewOpen()) return false;
            closeView();
            return closed = true;
        });
        check(closed && r.value("closedBy", "") == "user", "closedBy user: " + r.dump().substr(0, 200));
        check(pumpUntil([] { return !viewOpen(); }, 5s), "window gone");
    }

    setWebViewBackend(nullptr);
    fs::remove_all(dir, ec);
    if (g_failures) {
        std::printf("pluginwebview_test: %d failure(s)\n", g_failures);
        return 3;
    }
    std::printf("pluginwebview_test: all passed\n");
    return 0;
}
