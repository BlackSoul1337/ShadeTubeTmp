#pragma once
// The platform's browser view for the sync plugins' host.webview (plugins/WebView.h, docs/DEVELOPMENT.md 3.99).
//
//   Linux (PluginWebView_linux.cpp): WebKitGTK 6.0. A WebKitNetworkSession per plugin in <plugins>/<id>/webview
//     (cookies and site data persist and stay apart). Visible: a modal window over the app window, the viewport's size
//     (else 520x760). Hidden: an undecorated window the viewport's size (else 1024x768) at opacity 0 with no input
//     region: a view that is never shown on screen reports a 0x0 viewport and document.hidden, and its timers slow
//     down, so it is shown, unseen, and the app window is given the focus back.
//   Windows (PluginWebView_win.cpp): WebView2 with a user data folder per plugin; Navigate only once
//     AddScriptToExecuteOnDocumentCreated has answered. Hidden: a layered, fully transparent tool window that takes no
//     input or activation.
//   Android (PluginWebView_android.cpp + PluginWebView.java): the activity's WebView with androidx.webkit: a profile
//     per plugin (MULTI_PROFILE), the bridge by addDocumentStartJavaScript / addWebMessageListener. Hidden: alpha 0,
//     the viewport's size, never takes touches, focus or Back; the app going to the background destroys it
//     (webview_interrupted).
//   macOS: none (host.webview fails with unsupported_platform).
#include "plugins/WebView.h"

#include <functional>
#include <memory>

namespace st::app {

// The backend for setWebViewBackend(), or null on a platform without one. `parentWindow` gives the app window
// (HWND / GtkWindow*) when a view opens: visible views are modal over it, hidden ones hand the focus back to it.
std::shared_ptr<plugins::WebViewBackend> makePluginWebView(std::function<void*()> parentWindow);

#ifdef _WIN32
// The sign-in window's frame in the app's theme: a dark title bar (DWMWA_USE_IMMERSIVE_DARK_MODE) and its frame and
// background in `rgb` (0xRRGGBB). Asked each time a visible view opens; unset = the system's frame.
struct PluginWebViewFrame {
    bool dark = false;
    unsigned rgb = 0xFFFFFF;
};
void setPluginWebViewFrame(std::function<PluginWebViewFrame()> frame);
#endif

} // namespace st::app
