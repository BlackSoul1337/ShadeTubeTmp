#pragma once
// The app-wide proxy (core/Proxy) for a WebKitGTK network session (the sign-in window, the sync plugins' views):
// Sistem = the desktop's own proxy setting (GProxyResolver / GSettings), Kapalı = no proxy, HTTP / SOCKS5 = that
// server with its user name / password in the URI, with "Yerel adresleri atla" as WebKit's ignore list.
#include "core/Proxy.h"

#include <glib.h>
#include <webkit/webkit.h>

#include <string>

namespace st::app {

// user:password@ for a proxy URI, percent-encoded.
inline std::string proxyUserInfo(const proxy::Config& c) {
    if (c.user.empty()) return {};
    gchar* u = g_uri_escape_string(c.user.c_str(), nullptr, FALSE);
    gchar* p = g_uri_escape_string(c.password.c_str(), nullptr, FALSE);
    std::string out = std::string(u ? u : "") + (c.password.empty() ? "" : ":" + std::string(p ? p : "")) + "@";
    g_free(u);
    g_free(p);
    return out;
}

inline void applyWebKitProxy(WebKitNetworkSession* session) {
    const proxy::Config c = proxy::current();
    switch (c.mode) {
    case proxy::Mode::System: return;   // WEBKIT_NETWORK_PROXY_MODE_DEFAULT: the desktop's setting
    case proxy::Mode::Off: webkit_network_session_set_proxy_settings(session, WEBKIT_NETWORK_PROXY_MODE_NO_PROXY, nullptr); return;
    case proxy::Mode::Http:
    case proxy::Mode::Socks5: break;
    }
    if (!c.usable()) {
        // Never direct: a proxy that can't be used fails the page instead (an unreachable proxy address).
        WebKitNetworkProxySettings* s = webkit_network_proxy_settings_new("http://127.0.0.1:9", nullptr);
        webkit_network_session_set_proxy_settings(session, WEBKIT_NETWORK_PROXY_MODE_CUSTOM, s);
        webkit_network_proxy_settings_free(s);
        return;
    }
    const std::string host = c.host.find(':') != std::string::npos ? "[" + c.host + "]" : c.host;
    const std::string uri = std::string(c.mode == proxy::Mode::Socks5 ? "socks5://" : "http://") + proxyUserInfo(c) + host + ":" +
                            std::to_string(c.port);
    static const char* const kLocal[] = {"localhost", "127.0.0.0/8", "::1", "10.0.0.0/8", "172.16.0.0/12",
                                         "192.168.0.0/16", "169.254.0.0/16", "fe80::/10", "*.local", nullptr};
    WebKitNetworkProxySettings* s = webkit_network_proxy_settings_new(uri.c_str(), c.bypassLocal ? kLocal : nullptr);
    webkit_network_session_set_proxy_settings(session, WEBKIT_NETWORK_PROXY_MODE_CUSTOM, s);
    webkit_network_proxy_settings_free(s);
}

} // namespace st::app
