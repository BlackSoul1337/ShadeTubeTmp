#include "plugins/Host.h"

#include "core/Crypto.h"
#include "core/Http.h"
#include "core/Log.h"
#include "plugins/Store.h"

#include <YoutubeExplode/Exceptions.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <format>

namespace st::plugins {

using nlohmann::json;

namespace {

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string cut(std::string_view s, size_t max) {
    if (s.size() <= max) return std::string(s);
    size_t n = max;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;   // not inside a UTF-8 sequence
    return std::string(s.substr(0, n)) + "…";
}

bool token(std::string_view s) {
    return !s.empty() && s.size() <= 64 && std::all_of(s.begin(), s.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
    });
}

bool headerValue(std::string_view s) {
    return s.size() <= 16384 && std::none_of(s.begin(), s.end(), [](char c) { return c == '\r' || c == '\n' || c == '\0'; });
}

bool envAllowLocal() {
    const char* v = std::getenv("SHADETUBE_PLUGIN_ALLOW_LOCAL");
    return v && v[0] == '1';
}

} // namespace

// ---- LogBuffer ---------------------------------------------------------------------------------------------------

void LogBuffer::add(std::string_view level, std::string_view text) {
    std::lock_guard lock(mutex_);
    entries_.push_back({nowMs(), std::string(level), cut(text, kMaxText)});
    while (entries_.size() > kMaxEntries) entries_.pop_front();
}

std::vector<LogEntry> LogBuffer::entries() const {
    std::lock_guard lock(mutex_);
    return {entries_.begin(), entries_.end()};
}

void LogBuffer::clear() {
    std::lock_guard lock(mutex_);
    entries_.clear();
}

// ---- Host --------------------------------------------------------------------------------------------------------

Host::Host(Store& store, Manifest manifest, std::shared_ptr<LogBuffer> logs, HostOptions options)
    : store_(store), manifest_(std::move(manifest)), logs_(logs ? std::move(logs) : std::make_shared<LogBuffer>()),
      options_(options) {}

bool Host::allowLocal() const { return options_.allowLocal || envAllowLocal(); }

void Host::log(std::string_view levelIn, std::string_view text) {
    std::string level(levelIn);
    for (char& c : level) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (level == "warning") level = "warn";
    if (level == "log" || (level != "debug" && level != "info" && level != "warn" && level != "error")) level = "info";
    logs_->add(level, text);
    if (level == "warn") ST_LOG_WARN("plugin", "{}: {}", manifest_.id, cut(text, 500));
    else if (level == "error") ST_LOG_ERROR("plugin", "{}: {}", manifest_.id, cut(text, 500));
}

json Host::storageGet(const std::string& key) { return store_.storageGet(manifest_.id, key); }

void Host::storageSet(const std::string& key, const json& value) {
    try {
        store_.storageSet(manifest_.id, key, value);
    } catch (const StorageError& e) {
        throw HostError(e.what());
    }
}

void Host::storageRemove(const std::string& key) { store_.storageRemove(manifest_.id, key); }

json Host::settings() { return store_.settings(manifest_.id, true); }

std::optional<std::string> Host::secretGet(const std::string& key) { return store_.secretGet(manifest_.id, key); }

void Host::secretSet(const std::string& key, const std::string& value) {
    try {
        store_.secretSet(manifest_.id, key, value);
    } catch (const StorageError& e) {
        throw HostError(e.what());
    }
}

void Host::secretRemove(const std::string& key) { store_.secretRemove(manifest_.id, key); }

bool Host::urlAllowed(const std::string& url, std::string* why) const {
    const std::string host = urlHost(url);
    auto no = [&](std::string reason) {
        if (why) *why = std::move(reason);
        return false;
    };
    if (host.empty()) return no("not an http(s) URL (no user info, spaces, backslashes or escapes in the host)");
    if (!hostAllowed(manifest_.allowedDomains, host)) return no(host + " is not in the manifest's allowed_domains");
    if (allowLocal()) return true;
    if (!urlIsHttps(url)) return no("only https URLs may be fetched (" + host + ")");
    if (!http::publicUrl(url)) return no(host + " is this computer or its local network");
    return true;
}

json Host::fetch(const json& r, const YoutubeExplode::CancellationToken& ct, std::chrono::steady_clock::time_point latest) {
    if (!r.is_object()) throw HostError("http.fetch: the request is not an object");
    if (!r.contains("url") || !r["url"].is_string()) throw HostError("http.fetch: url is missing");
    http::HttpRequest request;
    request.url = r["url"].get<std::string>();
    request.method = r.value("method", std::string("GET"));
    for (char& c : request.method) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (!token(request.method) || request.method == "CONNECT" || request.method == "TRACE")
        throw HostError("http.fetch: method \"" + request.method + "\" is not allowed");
    if (const auto h = r.find("headers"); h != r.end() && !h->is_null()) {
        if (!h->is_object()) throw HostError("http.fetch: headers is not an object");
        if (h->size() > 100) throw HostError("http.fetch: too many headers");
        for (const auto& [name, value] : h->items()) {
            if (!token(name)) throw HostError("http.fetch: invalid header name \"" + cut(name, 64) + "\"");
            const std::string v = value.is_string() ? value.get<std::string>() : value.dump();
            if (!headerValue(v)) throw HostError("http.fetch: invalid value for header " + name);
            request.headers.emplace_back(name, v);
        }
    }
    const bool hasBody = r.contains("body") && !r["body"].is_null();
    const bool hasJson = r.contains("json");
    const bool hasB64 = r.contains("body_base64") && !r["body_base64"].is_null();
    if (int(hasBody) + int(hasJson) + int(hasB64) > 1) throw HostError("http.fetch: give one of body, json, body_base64");
    if (hasBody) {
        if (!r["body"].is_string()) throw HostError("http.fetch: body is not a string (use json for objects)");
        request.body = r["body"].get<std::string>();
    } else if (hasJson) {
        request.body = r["json"].dump(-1, ' ', false, json::error_handler_t::replace);
        if (!request.hasHeader("Content-Type")) request.headers.emplace_back("Content-Type", "application/json");
    } else if (hasB64) {
        const auto bytes = r["body_base64"].is_string() ? crypto::base64Decode(r["body_base64"].get<std::string>()) : std::nullopt;
        if (!bytes) throw HostError("http.fetch: body_base64 is not base64");
        request.body = *bytes;
    }
    if (request.body.size() > (size_t{16} << 20)) throw HostError("http.fetch: the body is larger than 16 MB");
    if (!request.body.empty() && !request.hasHeader("Content-Type"))
        request.headers.emplace_back("Content-Type", "text/plain;charset=UTF-8");   // as fetch() does for a string
    const std::string encoding = r.value("response_encoding", std::string("text"));
    if (encoding != "text" && encoding != "base64") throw HostError("http.fetch: response_encoding is text or base64");

    auto timeout = options_.defaultTimeout;
    if (const auto t = r.find("timeout_ms"); t != r.end() && t->is_number())
        timeout = std::chrono::milliseconds(std::clamp<int64_t>(t->get<int64_t>(), 1, options_.maxTimeout.count()));
    if (latest != std::chrono::steady_clock::time_point::max()) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(latest - std::chrono::steady_clock::now());
        if (left.count() <= 0) throw HostError("http.fetch: no time left for the request");
        timeout = std::min(timeout, left);
    }

    std::string refused;
    http::Limits limits;
    limits.maxBytes = options_.maxResponseBytes;
    limits.timeout = timeout;
    limits.allowUrl = [this, &refused](const std::string& url) { return urlAllowed(url, &refused); };
    // The first URL is checked here too, so a plugin reads why (sendLimited checks it again, with every hop).
    if (std::string why; !urlAllowed(request.url, &why)) throw HostError("http.fetch: refused: " + why);
    std::string finalUrl;
    http::HttpResponse response;
    try {
        response = http::sendLimited(std::move(request), limits, ct, &finalUrl);
    } catch (const http::RefusedUrl&) {
        throw HostError("http.fetch: refused: " + refused);
    } catch (const YoutubeExplode::Exceptions::OperationCanceledException&) {
        throw HostError("http.fetch: cancelled");
    } catch (const std::exception& e) {
        throw HostError(std::string("http.fetch: ") + e.what());
    }
    json headers = json::object();
    for (const auto& [name, value] : response.headers) {
        std::string lower = name;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        auto& slot = headers[lower];
        slot = slot.is_string() ? json(slot.get<std::string>() + ", " + value) : json(value);
    }
    json out = {{"status", response.statusCode}, {"url", finalUrl}, {"headers", std::move(headers)}};
    if (encoding == "base64") out["body_base64"] = crypto::base64Encode(response.body);
    else out["body"] = std::move(response.body);
    return out;
}

} // namespace st::plugins
