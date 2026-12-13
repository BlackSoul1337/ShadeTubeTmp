// PluginWebView where there is none (macOS): host.webview fails with unsupported_platform (app/PluginWebView.h).
#include "app/PluginWebView.h"

namespace st::app {

std::shared_ptr<plugins::WebViewBackend> makePluginWebView(std::function<void*()>) { return nullptr; }

} // namespace st::app
