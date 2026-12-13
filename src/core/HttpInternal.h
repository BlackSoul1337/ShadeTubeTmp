#pragma once
// core/Http internals shared by Http.cpp and the platform transports (Http_win.cpp / Http_linux.cpp). Not for other
// modules.
#include <YoutubeExplode/Http/HttpClient.hpp>

#include <atomic>
#include <string>
#include <string_view>

namespace st::http::detail {

extern const char kUserAgent[];   // a browser's, as YouTube and the other web APIs expect
bool startsWithNoCase(std::string_view s, std::string_view prefix);

// cancelAll() was called: the app is quitting.
extern std::atomic<bool> g_quitting;
inline bool quitting() { return g_quitting.load(std::memory_order_relaxed); }
// A request that only reads (GET, HEAD): the kind cancelAll() stops.
bool readOnly(std::string_view method);

// sendLimited(): request headers the transport sets itself (Host, Content-Length...), ignored in a caller's request.
bool transportHeader(std::string_view name);
// "scheme://host:port" of an http(s) URL, lowercase, the default port filled in; "" for anything else.
std::string origin(std::string_view url);
// sendLimited(): turns `request` into the request a 3xx answer with `location` asks for. False when that redirect is
// not followed (no Location, https to plain http): the answer then comes back as it is.
bool redirectRequest(YoutubeExplode::Http::HttpRequest& request, int status, std::string_view location);
inline bool redirectStatus(int s) { return s == 301 || s == 302 || s == 303 || s == 307 || s == 308; }

} // namespace st::http::detail
