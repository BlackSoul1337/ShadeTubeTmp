// core/Http on Windows: the shared transport (YoutubeExplode's WinHTTP client per proxy kind) and getLimited() on
// WinHTTP. The platform-neutral part is in Http.cpp.
#include "core/Http.h"

#include "core/HttpInternal.h"
#include "core/Log.h"
#include "core/Proxy.h"
#include "core/Utf.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>

#include <YoutubeExplode/Exceptions.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <format>
#include <mutex>
#include <thread>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "ws2_32.lib")

namespace st::http {

namespace {

using detail::kUserAgent;
using detail::quitting;
using detail::startsWithNoCase;
using YoutubeExplode::Exceptions::OperationCanceledException;

struct Handle {
    HINTERNET h;
    explicit Handle(HINTERNET handle) : h(handle) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() {
        if (h) WinHttpCloseHandle(h);
    }
    operator HINTERNET() const { return h; }
};

// SHADETUBE_OFFLINE: a proxy whose name never resolves (".invalid", RFC 6761), so every request fails the way it does
// on a PC without a connection: at the name lookup.
constexpr char kDeadProxy[] = "http://shadetube-offline.invalid:9";

// The app-wide proxy (core/Proxy): a session per kind, the one for the setting now.
HINTERNET limitedSession() {
    if (simulatedOffline()) {
        static const HINTERNET dead = WinHttpOpen(toWide(kUserAgent).c_str(), WINHTTP_ACCESS_TYPE_NAMED_PROXY,
                                                  toWide(kDeadProxy + 7).c_str(), WINHTTP_NO_PROXY_BYPASS, 0);
        return dead;
    }
    static proxy::SessionSet sessions(toWide(kUserAgent));
    return static_cast<HINTERNET>(sessions.get());
}

// YoutubeExplode's transport, one client per proxy kind (each its own WinHTTP session and connection pool), picked per
// request: a change of the setting applies to the next request.
class ProxiedClient final : public YoutubeExplode::Http::IHttpClient {
public:
    HttpResponse send(const HttpRequest& request, const CancellationToken& ct) override {
        // cancelAll: a read is not started any more (one under way finishes: YoutubeExplode's WinHTTP client has no
        // way in).
        if (quitting() && detail::readOnly(request.method)) throw OperationCanceledException();
        return pick()->send(request, ct);
    }

private:
    std::shared_ptr<IHttpClient> pick() {
        const auto kind = proxy::sessionKind();
        std::lock_guard lock(m_);
        auto& c = clients_[static_cast<int>(kind)];
        if (!c) {
            YoutubeExplode::Http::HttpClientOptions o;
            o.timeout = std::chrono::seconds(20);
            if (kind == proxy::SessionKind::None) o.proxy = "direct";
            else if (kind == proxy::SessionKind::Bridge) o.proxy = toUtf8(proxy::bridgeProxyName());
            c = YoutubeExplode::Http::createDefaultHttpClient(o);
        }
        return c;
    }
    std::mutex m_;
    std::shared_ptr<IHttpClient> clients_[3];
};

std::wstring queryHeader(HINTERNET req, DWORD info) {
    DWORD size = 0;
    WinHttpQueryHeaders(req, info, WINHTTP_HEADER_NAME_BY_INDEX, WINHTTP_NO_OUTPUT_BUFFER, &size, WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || size == 0) return {};
    std::wstring value(size / sizeof(wchar_t), L'\0');
    if (!WinHttpQueryHeaders(req, info, WINHTTP_HEADER_NAME_BY_INDEX, value.data(), &size, WINHTTP_NO_HEADER_INDEX)) return {};
    value.resize(size / sizeof(wchar_t));
    return value;
}


// ---- sendLimited's call: cancellation and the connection's address ----

// Whether a request on limitedSession() connects to its target itself (no proxy between): only then is the address
// WinHTTP reports for the connection the target's. The bridge (HTTP / SOCKS5) and SHADETUBE_OFFLINE's dead proxy are
// proxies; Sistem is direct unless Windows' setting names a proxy or an auto-config script (WPAD's automatic detection
// alone counts as direct: on a network where it finds a proxy on the LAN, plugin requests are refused - set the proxy
// in Ayarlar › Bağlantılar then).
bool directConnection() {
    if (simulatedOffline()) return false;
    switch (proxy::sessionKind()) {
    case proxy::SessionKind::None: return true;
    case proxy::SessionKind::Bridge: return false;
    case proxy::SessionKind::Automatic: break;
    }
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG c{};
    if (!WinHttpGetIEProxyConfigForCurrentUser(&c)) return true;
    const bool named = (c.lpszProxy && *c.lpszProxy) || (c.lpszAutoConfigUrl && *c.lpszAutoConfigUrl);
    for (LPWSTR p : {c.lpszProxy, c.lpszProxyBypass, c.lpszAutoConfigUrl})
        if (p) GlobalFree(p);
    return !named;
}

std::string addressText(const SOCKADDR_STORAGE& a) {
    wchar_t text[INET6_ADDRSTRLEN] = {};
    if (a.ss_family == AF_INET) InetNtopW(AF_INET, &reinterpret_cast<const sockaddr_in*>(&a)->sin_addr, text, INET6_ADDRSTRLEN);
    else if (a.ss_family == AF_INET6) InetNtopW(AF_INET6, &reinterpret_cast<const sockaddr_in6*>(&a)->sin6_addr, text, INET6_ADDRSTRLEN);
    return toUtf8(text);
}

// One sendLimited() call. The request handle of the hop under way is closed once: by the hop when it is done, or early
// to stop a WinHTTP call that is waiting (a connection, a server that never answers, a body that never ends): by the
// watching thread when `ct` fires, or by the status callback when the connection reached an address allowAddress
// refuses (before the request is written to it). A closed handle makes the waiting call fail at once.
class LimitedCall {
public:
    LimitedCall(const Limits& limits, const CancellationToken& ct) : limits_(limits), ct_(ct) {
        watcher_ = std::thread([this] { watch(); });
    }
    ~LimitedCall() {
        {
            std::lock_guard lock(m_);
            done_ = true;
        }
        cv_.notify_all();
        watcher_.join();
        close();
    }
    LimitedCall(const LimitedCall&) = delete;
    LimitedCall& operator=(const LimitedCall&) = delete;

    // The hop's request handle (the previous one is closed). `check`: report the connection's address to allowAddress.
    void start(HINTERNET con, HINTERNET req, bool check) {
        close();
        std::lock_guard lock(m_);
        con_ = con;
        req_ = req;
        if (check && limits_.allowAddress) {
            DWORD_PTR self = reinterpret_cast<DWORD_PTR>(this);
            WinHttpSetOption(req, WINHTTP_OPTION_CONTEXT_VALUE, &self, sizeof self);
            WinHttpSetStatusCallback(req, &LimitedCall::status, WINHTTP_CALLBACK_FLAG_CONNECT_TO_SERVER, 0);
        }
        if (cancelled_) closeLocked();
    }
    void close() {
        std::lock_guard lock(m_);
        closeLocked();
    }
    // After a WinHTTP call failed: why, when this call stopped it.
    void rethrow(const std::string& host) {
        std::lock_guard lock(m_);
        if (!refused_.empty()) throw RefusedUrl(std::format("{} connected to {}, a local address", host, refused_));
        if (cancelled_) throw OperationCanceledException();
    }

private:
    static void CALLBACK status(HINTERNET, DWORD_PTR context, DWORD code, LPVOID info, DWORD) {
        if (code != WINHTTP_CALLBACK_STATUS_CONNECTED_TO_SERVER || !context) return;
        auto* self = reinterpret_cast<LimitedCall*>(context);
        const std::string address = info ? toUtf8(static_cast<const wchar_t*>(info)) : std::string{};
        if (self->limits_.allowAddress(address)) return;
        std::lock_guard lock(self->m_);
        self->refused_ = address.empty() ? std::string("an unknown address") : address;
        self->closeLocked(false);   // the request is not written to this connection
    }
    // The request handle (stops what waits on it); the connection's with it, unless the status callback runs inside
    // a call on the request now: that one goes with the next start() or the end.
    void closeLocked(bool connectionToo = true) {
        if (req_) {
            WinHttpSetStatusCallback(req_, nullptr, 0, 0);
            WinHttpCloseHandle(req_);
            req_ = nullptr;
        }
        if (con_ && connectionToo) {
            WinHttpCloseHandle(con_);
            con_ = nullptr;
        }
    }
    void watch() {
        std::unique_lock lock(m_);
        while (!done_) {
            if (ct_.isCancellationRequested()) {
                cancelled_ = true;
                closeLocked();
                return;
            }
            cv_.wait_for(lock, std::chrono::milliseconds(50));
        }
    }

    const Limits& limits_;
    CancellationToken ct_;
    std::mutex m_;
    std::condition_variable cv_;
    std::thread watcher_;
    HINTERNET con_ = nullptr, req_ = nullptr;
    bool done_ = false, cancelled_ = false;
    std::string refused_;
};

} // namespace

bool simulatedOffline() {
    static const bool offline = [] {
        wchar_t v[8] = {};
        const bool on = GetEnvironmentVariableW(L"SHADETUBE_OFFLINE", v, 8) > 0 && v[0] == L'1';
        if (on) ST_LOG_WARN("http", "SHADETUBE_OFFLINE: every request of the shared transport fails as if offline");
        return on;
    }();
    return offline;
}

std::shared_ptr<YoutubeExplode::Http::IHttpClient> client() {
    static const std::shared_ptr<YoutubeExplode::Http::IHttpClient> instance = []() -> std::shared_ptr<YoutubeExplode::Http::IHttpClient> {
        if (simulatedOffline())
            return YoutubeExplode::Http::createDefaultHttpClient({std::chrono::seconds(20), std::string(kDeadProxy), {}});
        return std::make_shared<ProxiedClient>();
    }();
    return instance;
}

// WinHTTP notices a network change by itself (its pooled connections fail over at once).
void networkChanged() {}

bool isLocalUrl(std::string_view url, bool resolve) {
    // The host exactly as WinHTTP will see it.
    const std::wstring wide = toWide(url);
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof parts;
    parts.dwHostNameLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts) || !parts.lpszHostName || !parts.dwHostNameLength) return false;
    if (parts.nScheme != INTERNET_SCHEME_HTTP && parts.nScheme != INTERNET_SCHEME_HTTPS) return false;
    return isLocalHost(toUtf8(std::wstring_view(parts.lpszHostName, parts.dwHostNameLength)), resolve);
}

HttpResponse getLimited(const std::string& firstUrl, const Limits& limits, const CancellationToken& ct) {
    using Clock = std::chrono::steady_clock;
    ct.throwIfCancellationRequested();
    const auto deadline = Clock::now() + limits.timeout;
    auto left = [&](const char* stage) -> DWORD {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (ms <= 0) throw std::runtime_error(std::format("{} timed out", stage));
        return static_cast<DWORD>(std::min<long long>(ms, 60000));
    };
    auto failed = [](const char* stage) {
        const DWORD e = GetLastError();
        return std::runtime_error(e == ERROR_WINHTTP_TIMEOUT ? std::format("{} timed out", stage)
                                                             : std::format("{} failed (WinHTTP {})", stage, e));
    };
    if (!limitedSession()) throw std::runtime_error("WinHTTP unavailable");

    // Redirects are followed by this loop (WinHTTP's own following is off): each target is checked before a request
    // goes to it, which WinHTTP's automatic redirects never allowed (a public favicon or feed answering 302 to
    // http://192.168.1.1/... made a request into the user's network).
    std::string url = firstUrl;
    for (int hop = 0;; ++hop) {
        if (quitting()) throw OperationCanceledException();
        const std::wstring wide = toWide(url);
        URL_COMPONENTS parts{};
        parts.dwStructSize = sizeof parts;
        parts.dwHostNameLength = parts.dwUrlPathLength = parts.dwExtraInfoLength = parts.dwSchemeLength = static_cast<DWORD>(-1);
        if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts) || !parts.lpszHostName || !parts.dwHostNameLength ||
            (parts.nScheme != INTERNET_SCHEME_HTTP && parts.nScheme != INTERNET_SCHEME_HTTPS))
            throw std::runtime_error(hop == 0 ? "invalid URL" : "invalid redirect");
        const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
        if (limits.allowUrl && !limits.allowUrl(url)) {
            if (quitting()) throw OperationCanceledException();   // the check gave up on the name's lookup
            throw RefusedUrl(std::format("{}{} refused", hop == 0 ? "" : "redirect to ", toUtf8(host)));
        }
        std::wstring path(parts.lpszUrlPath ? std::wstring(parts.lpszUrlPath, parts.dwUrlPathLength) : std::wstring{});
        if (parts.lpszExtraInfo) path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
        if (path.empty()) path = L"/";
        const bool secure = parts.nScheme == INTERNET_SCHEME_HTTPS;

        Handle con(WinHttpConnect(limitedSession(), host.c_str(), parts.nPort, 0));
        if (!con) throw failed("connect");
        Handle req(WinHttpOpenRequest(con, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                      secure ? WINHTTP_FLAG_SECURE : 0));
        if (!req) throw failed("open");
        DWORD t = left("connect");
        WinHttpSetTimeouts(req, static_cast<int>(t), static_cast<int>(t), static_cast<int>(t), static_cast<int>(t));
        DWORD features = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &features, sizeof features);
        DWORD decompress = WINHTTP_DECOMPRESSION_FLAG_ALL;   // sends Accept-Encoding; the cap counts decompressed bytes
        WinHttpSetOption(req, WINHTTP_OPTION_DECOMPRESSION, &decompress, sizeof decompress);
        // Wikimedia (artist photos from Commons via Wikidata) answers a browser-like agent from a non-browser with HTTP
        // 429: its User-Agent policy wants the client named, as MusicBrainz does (musicbrainz/Net). Every hop on its
        // hosts gets the header (the redirect to upload.wikimedia.org too).
        auto endsWith = [&host](std::wstring_view s) {
            return host.size() >= s.size() && _wcsicmp(host.c_str() + host.size() - s.size(), s.data()) == 0;
        };
        if (endsWith(L"wikimedia.org") || endsWith(L"wikipedia.org") || endsWith(L"wikidata.org"))
            WinHttpAddRequestHeaders(req, L"User-Agent: ShadeTube/0.11 ( https://github.com/shadesofdeath/ShadeTube )", static_cast<DWORD>(-1),
                                     WINHTTP_ADDREQ_FLAG_REPLACE | WINHTTP_ADDREQ_FLAG_ADD);
        if (quitting()) throw OperationCanceledException();
        if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) throw failed("send");
        if (!WinHttpReceiveResponse(req, nullptr)) throw failed("receive");

        HttpResponse response;
        DWORD status = 0, statusSize = sizeof status;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status,
                            &statusSize, WINHTTP_NO_HEADER_INDEX);
        response.statusCode = static_cast<int>(status);
        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            // As WinHTTP's default policy did: never from https down to plain http (that answer comes back as it is).
            std::string next = resolveUrl(url, toUtf8(queryHeader(req, WINHTTP_QUERY_LOCATION)));
            if (!next.empty() && !(secure && startsWithNoCase(next, "http://"))) {
                if (hop >= kMaxRedirects) throw std::runtime_error("too many redirects");
                url = std::move(next);
                continue;
            }
        }
        const std::string type = toUtf8(queryHeader(req, WINHTTP_QUERY_CONTENT_TYPE));
        response.headers.emplace_back("Content-Type", type);
        if (!response.isSuccessStatusCode()) return response;
        if (limits.accept && !limits.accept(type)) throw std::runtime_error(std::format("unexpected content type \"{}\"", type));
        if (const std::wstring len = queryHeader(req, WINHTTP_QUERY_CONTENT_LENGTH);
            !len.empty() && _wtoi64(len.c_str()) > static_cast<int64_t>(limits.maxBytes))
            throw std::runtime_error("response too large");

        char buf[16384];
        for (;;) {
            ct.throwIfCancellationRequested();
            if (quitting()) throw OperationCanceledException();
            t = left("read");
            WinHttpSetOption(req, WINHTTP_OPTION_RECEIVE_TIMEOUT, &t, sizeof t);
            DWORD available = 0;
            if (!WinHttpQueryDataAvailable(req, &available)) throw failed("read");
            if (available == 0) break;
            DWORD got = 0;
            if (!WinHttpReadData(req, buf, std::min(available, static_cast<DWORD>(sizeof buf)), &got)) throw failed("read");
            if (got == 0) break;
            if (response.body.size() + got > limits.maxBytes) throw std::runtime_error("response too large");
            response.body.append(buf, got);
        }
        return response;
    }
}

HttpResponse sendLimited(HttpRequest request, const Limits& limits, const CancellationToken& ct, std::string* finalUrl) {
    using Clock = std::chrono::steady_clock;
    ct.throwIfCancellationRequested();
    const auto deadline = Clock::now() + limits.timeout;
    auto left = [&](const char* stage) -> DWORD {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (ms <= 0) throw std::runtime_error(std::format("{} timed out", stage));
        return static_cast<DWORD>(std::min<long long>(ms, 120000));
    };
    auto failed = [](const char* stage) {
        const DWORD e = GetLastError();
        return std::runtime_error(e == ERROR_WINHTTP_TIMEOUT ? std::format("{} timed out", stage)
                                                             : std::format("{} failed (WinHTTP {})", stage, e));
    };
    if (!limitedSession()) throw std::runtime_error("WinHTTP unavailable");
    if (request.method.empty()) request.method = "GET";
    for (char& c : request.method) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if ((request.method == "GET" || request.method == "HEAD") && !request.body.empty())
        throw std::invalid_argument("a GET or HEAD request has no body");
    std::erase_if(request.headers, [](const auto& h) { return detail::transportHeader(h.first); });
    const bool checkAddress = limits.allowAddress && directConnection();
    LimitedCall call(limits, ct);
    // A WinHTTP call failed: this call's reason first (ct fired, a refused address), else the stage's.
    auto fail = [&](const char* stage, const std::wstring& host) {
        const DWORD e = GetLastError();
        call.rethrow(toUtf8(host));
        SetLastError(e);
        return failed(stage);
    };

    for (int hop = 0;; ++hop) {
        const bool reads = detail::readOnly(request.method);
        if (reads && quitting()) throw OperationCanceledException();
        const std::wstring wide = toWide(request.url);
        URL_COMPONENTS parts{};
        parts.dwStructSize = sizeof parts;
        parts.dwHostNameLength = parts.dwUrlPathLength = parts.dwExtraInfoLength = parts.dwSchemeLength = static_cast<DWORD>(-1);
        if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts) || !parts.lpszHostName || !parts.dwHostNameLength ||
            (parts.nScheme != INTERNET_SCHEME_HTTP && parts.nScheme != INTERNET_SCHEME_HTTPS))
            throw std::runtime_error(hop == 0 ? "invalid URL" : "invalid redirect");
        const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
        if (limits.allowUrl && !limits.allowUrl(request.url)) {
            if (quitting()) throw OperationCanceledException();
            throw RefusedUrl(std::format("{}{} refused", hop == 0 ? "" : "redirect to ", toUtf8(host)));
        }
        std::wstring path(parts.lpszUrlPath ? std::wstring(parts.lpszUrlPath, parts.dwUrlPathLength) : std::wstring{});
        if (parts.lpszExtraInfo) path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
        if (path.empty()) path = L"/";
        const bool secure = parts.nScheme == INTERNET_SCHEME_HTTPS;

        const HINTERNET con = WinHttpConnect(limitedSession(), host.c_str(), parts.nPort, 0);
        if (!con) throw failed("connect");
        const HINTERNET req = WinHttpOpenRequest(con, toWide(request.method).c_str(), path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                                 WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0);
        if (!req) {
            const DWORD e = GetLastError();
            WinHttpCloseHandle(con);
            SetLastError(e);
            throw failed("open");
        }
        call.start(con, req, checkAddress);   // both closed by `call` (the next hop, the end, or early to stop it)
        DWORD t = left("connect");
        WinHttpSetTimeouts(req, static_cast<int>(t), static_cast<int>(t), static_cast<int>(t), static_cast<int>(t));
        // With the address checked, a connection of its own (a pooled one was not checked for this request).
        DWORD features = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_REDIRECTS | (checkAddress ? WINHTTP_DISABLE_KEEP_ALIVE : 0);
        WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &features, sizeof features);
        DWORD decompress = WINHTTP_DECOMPRESSION_FLAG_ALL;
        WinHttpSetOption(req, WINHTTP_OPTION_DECOMPRESSION, &decompress, sizeof decompress);
        std::wstring headers;
        for (const auto& [name, value] : request.headers) headers += toWide(name) + L": " + toWide(value) + L"\r\n";
        if (!headers.empty() &&
            !WinHttpAddRequestHeaders(req, headers.c_str(), static_cast<DWORD>(-1), WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE))
            throw std::runtime_error("invalid request header");
        if (request.body.size() > 0xFFFFFFFFull) throw std::runtime_error("request body too large");
        if (reads && quitting()) throw OperationCanceledException();
        ct.throwIfCancellationRequested();
        void* body = request.body.empty() ? WINHTTP_NO_REQUEST_DATA : request.body.data();
        const DWORD bodySize = static_cast<DWORD>(request.body.size());
        if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, body, bodySize, bodySize, 0)) throw fail("send", host);
        if (!WinHttpReceiveResponse(req, nullptr)) throw fail("receive", host);
        call.rethrow(toUtf8(host));
        if (checkAddress) {
            // The status callback refuses before the request is written; this reads the connection that answered,
            // in case WinHTTP took one the callback did not see: its answer never reaches the caller.
            WINHTTP_CONNECTION_INFO info{};
            info.cbSize = sizeof info;
            DWORD size = sizeof info;
            if (WinHttpQueryOption(req, WINHTTP_OPTION_CONNECTION_INFO, &info, &size)) {
                const std::string address = addressText(info.RemoteAddress);
                if (!address.empty() && !limits.allowAddress(address))
                    throw RefusedUrl(std::format("{} connected to {}, a local address", toUtf8(host), address));
            }
        }

        HttpResponse response;
        DWORD status = 0, statusSize = sizeof status;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status,
                            &statusSize, WINHTTP_NO_HEADER_INDEX);
        response.statusCode = static_cast<int>(status);
        // Every header of this response: the raw head, one per line after the status line.
        const std::string raw = toUtf8(queryHeader(req, WINHTTP_QUERY_RAW_HEADERS_CRLF));
        for (size_t at = raw.find("\r\n"); at != std::string::npos && at + 2 < raw.size();) {
            const size_t end = raw.find("\r\n", at + 2);
            const std::string line = raw.substr(at + 2, (end == std::string::npos ? raw.size() : end) - at - 2);
            if (const size_t colon = line.find(':'); colon != std::string::npos && colon > 0) {
                size_t v = colon + 1;
                while (v < line.size() && (line[v] == ' ' || line[v] == '\t')) ++v;
                response.headers.emplace_back(line.substr(0, colon), line.substr(v));
            }
            at = end;
        }
        const std::string location = toUtf8(queryHeader(req, WINHTTP_QUERY_LOCATION));
        if (detail::redirectStatus(response.statusCode) && !location.empty()) {
            if (detail::redirectRequest(request, response.statusCode, location)) {
                if (hop >= kMaxRedirects) throw std::runtime_error("too many redirects");
                continue;
            }
            if (finalUrl) *finalUrl = request.url;
            return response;   // not followed (https to http): as it is, without its body
        }
        const std::string type = toUtf8(queryHeader(req, WINHTTP_QUERY_CONTENT_TYPE));
        if (response.isSuccessStatusCode() && limits.accept && !limits.accept(type))
            throw std::runtime_error(std::format("unexpected content type \"{}\"", type));
        // A HEAD answer, 204 and 304 have no body whatever Content-Length says.
        const bool hasBody = request.method != "HEAD" && response.statusCode != 204 && response.statusCode != 304;
        if (const std::wstring len = queryHeader(req, WINHTTP_QUERY_CONTENT_LENGTH);
            hasBody && !len.empty() && _wtoi64(len.c_str()) > static_cast<int64_t>(limits.maxBytes))
            throw std::runtime_error("response too large");

        char buf[16384];
        for (; hasBody;) {
            ct.throwIfCancellationRequested();
            if (reads && quitting()) throw OperationCanceledException();
            t = left("read");
            WinHttpSetOption(req, WINHTTP_OPTION_RECEIVE_TIMEOUT, &t, sizeof t);
            DWORD available = 0;
            if (!WinHttpQueryDataAvailable(req, &available)) throw fail("read", host);
            if (available == 0) break;
            DWORD got = 0;
            if (!WinHttpReadData(req, buf, std::min(available, static_cast<DWORD>(sizeof buf)), &got)) throw fail("read", host);
            if (got == 0) break;
            if (response.body.size() + got > limits.maxBytes) throw std::runtime_error("response too large");
            response.body.append(buf, got);
        }
        call.rethrow(toUtf8(host));
        if (finalUrl) *finalUrl = request.url;
        return response;
    }
}

} // namespace st::http
