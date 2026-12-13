#include "plugins/WebView.h"

#include <algorithm>
#include <cctype>
#include <utility>

namespace st::plugins {

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;

namespace {

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string scheme(const std::string& url) {
    const size_t colon = url.find(':');
    if (colon == std::string::npos || colon == 0) return {};
    for (size_t i = 0; i < colon; ++i) {
        const char c = url[i];
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '+' && c != '-' && c != '.') return {};
    }
    return lower(url.substr(0, colon));
}

std::string cutText(std::string s, size_t max) {
    if (s.size() <= max) return s;
    size_t n = max;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;   // not inside a UTF-8 sequence
    s.resize(n);
    s += "…";
    return s;
}

int dimension(const json& v, const char* name) {
    if (!v.is_number_integer() && !v.is_number_unsigned()) {
        if (v.is_number_float() && v.get<double>() == static_cast<double>(static_cast<int64_t>(v.get<double>())))
            return dimension(json(static_cast<int64_t>(v.get<double>())), name);
        throw WebViewError("bad_options", std::string("webview.open: viewport.") + name + " is not a whole number");
    }
    const int64_t n = v.get<int64_t>();
    if (n < 100 || n > 4000)
        throw WebViewError("bad_options", std::string("webview.open: viewport.") + name + " must be 100 to 4000");
    return static_cast<int>(n);
}

std::string stringOption(const json& j, const char* name) {
    const auto it = j.find(name);
    if (it == j.end() || it->is_null()) return {};
    if (!it->is_string()) throw WebViewError("bad_options", std::string("webview.open: ") + name + " is not a string");
    return it->get<std::string>();
}

std::mutex backendMutex;
std::shared_ptr<WebViewBackend> backend;

} // namespace

// ---- options ----

WebViewOptions WebViewOptions::parse(const json& j) {
    if (!j.is_object()) throw WebViewError("bad_options", "webview.open: the options are not an object");
    WebViewOptions o;
    o.url = stringOption(j, "url");
    if (o.url.empty()) throw WebViewError("bad_options", "webview.open: url is missing");
    if (const auto it = j.find("visible"); it != j.end() && !it->is_null()) {
        if (!it->is_boolean()) throw WebViewError("bad_options", "webview.open: visible is not true or false");
        o.visible = it->get<bool>();
    }
    o.userAgent = stringOption(j, "user_agent");
    if (o.userAgent.size() > 512) throw WebViewError("bad_options", "webview.open: user_agent is longer than 512 bytes");
    for (const char c : o.userAgent)
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f)
            throw WebViewError("bad_options", "webview.open: user_agent has a control character");
    if (const auto it = j.find("viewport"); it != j.end() && !it->is_null()) {
        if (!it->is_object() || !it->contains("width") || !it->contains("height"))
            throw WebViewError("bad_options", "webview.open: viewport is not {width, height}");
        o.viewportWidth = dimension((*it)["width"], "width");
        o.viewportHeight = dimension((*it)["height"], "height");
    }
    o.preloadJs = stringOption(j, "preload_js");
    if (o.preloadJs.size() > kMaxPreloadBytes) throw WebViewError("bad_options", "webview.open: preload_js is over 256 KB");
    o.doneUrlPrefix = stringOption(j, "done_url_prefix");
    if (!o.doneUrlPrefix.empty() && scheme(o.doneUrlPrefix).empty())
        throw WebViewError("bad_options", "webview.open: done_url_prefix is not a URL");
    if (const auto it = j.find("timeout_ms"); it != j.end() && !it->is_null()) {
        if (!it->is_number() || it->get<double>() < 1)
            throw WebViewError("bad_options", "webview.open: timeout_ms is not a positive number");
        const double ms = std::min(it->get<double>(), static_cast<double>(kMaxTimeout.count()));
        o.timeout = std::chrono::milliseconds(static_cast<int64_t>(ms));
    } else if (!o.visible) {
        o.timeout = kHiddenTimeout;
    }
    return o;
}

// ---- the request ----

std::vector<std::string> WebViewRequest::originRules() const {
    std::vector<std::string> rules;
    for (const std::string& d : allowedDomains) {
        rules.push_back("https://" + d);
        if (allowLocal) rules.push_back("http://" + d);
    }
    return rules;
}

bool WebViewRequest::originAllowed(const std::string& url) const {
    const std::string s = scheme(url);
    if (s != "https" && !(allowLocal && s == "http")) return false;
    const std::string host = urlHost(url);
    return !host.empty() && hostAllowed(allowedDomains, host);
}

std::string WebViewRequest::bridgeScript(const std::string& transport) const {
    json domains = json::array();
    for (const std::string& d : allowedDomains) domains.push_back(d);
    std::string s;
    s += "(function () {\n\"use strict\";\n";
    // Only the top frame of a page on allowed_domains (the platform's allow-list says the same; this is the second
    // check, also for platforms that inject into every page).
    s += "try { if (window.top !== window) return; } catch (e) { return; }\n";
    s += "var allowed = " + domains.dump() + ", local = " + (allowLocal ? "true" : "false") + ";\n";
    s += R"JS(var proto = location.protocol;
if (proto !== "https:" && !(local && proto === "http:")) return;
var host = String(location.hostname).toLowerCase().replace(/^\[|\]$/g, "").replace(/\.$/, "");
var ok = false;
for (var i = 0; i < allowed.length && !ok; i++) {
  var d = allowed[i];
  if (d.slice(0, 2) === "*.") { var tail = d.slice(1); ok = host.length > tail.length && host.slice(-tail.length) === tail; }
  else ok = host === d;
}
if (!ok || Object.prototype.hasOwnProperty.call(window, "__shadetubeBridge")) return;
)JS";
    s += "var send = (function () { try { return (" + transport + "); } catch (e) { return null; } })();\n";
    s += "if (typeof send !== \"function\") return;\n";
    s += "var nonce = " + json(nonce).dump() + ";\n";
    s += R"JS(var stringify = JSON.stringify, done = false;
var post = function (t, v) { try { send(stringify({ n: nonce, t: t, v: v })); } catch (e) {} };
var asText = function (v) {
  if (typeof v === "string") return v;
  try { var j = stringify(v); return j === undefined ? "null" : j; } catch (e) { return String(v); }
};
var bridge = Object.freeze({
  resolve: function (jsonString) { if (done) return; done = true; post("resolve", asText(jsonString)); },
  reject: function (reason) {
    if (done) return; done = true;
    post("reject", reason instanceof Error ? String(reason.message) : (typeof reason === "string" ? reason : asText(reason)));
  },
  postMessage: function (jsonString) { post("message", asText(jsonString)); },
});
Object.defineProperty(window, "__shadetubeBridge", { value: bridge, writable: false, enumerable: false, configurable: false });
)JS";
    if (!options.preloadJs.empty()) {
        s += "try {\n(function () {\n";
        s += options.preloadJs;
        s += "\n}).call(window);\n} catch (e) { post(\"error\", String(e && e.stack ? e.stack : e)); }\n";
    }
    s += "})();\n";
    return s;
}

// ---- the session ----

WebViewSession::WebViewSession(WebViewRequest request, Post postToUi)
    : request_(std::move(request)), post_(std::move(postToUi)) {}

void WebViewSession::finish(WebViewOutcome outcome) {
    {
        std::lock_guard lock(mutex_);
        if (outcome_) return;
        if (outcome.finalUrl.empty()) outcome.finalUrl = lastUrl_;
        outcome_ = std::move(outcome);
    }
    changed_.notify_all();
    closeView();
}

void WebViewSession::closeView() {
    std::function<void()> closer;
    {
        std::lock_guard lock(mutex_);
        if (!outcome_ || !closer_ || closeQueued_ || closed_) return;
        closeQueued_ = true;
        closer = closer_;
    }
    post_(std::move(closer));
}

bool WebViewSession::finished() const {
    std::lock_guard lock(mutex_);
    return outcome_.has_value();
}

bool WebViewSession::onNavigation(const std::string& url) {
    if (finished()) return true;
    const WebViewOptions& o = request_.options;
    if (!o.doneUrlPrefix.empty() && url.compare(0, o.doneUrlPrefix.size(), o.doneUrlPrefix) == 0) {
        WebViewOutcome out;
        out.ok = true;
        out.closedBy = "done_url";
        out.finalUrl = url;
        finish(std::move(out));
        return true;
    }
    const std::string s = scheme(url);
    if (s == "http" || s == "https" || s == "about" || s == "data" || s == "blob") return false;
    if (request_.log) request_.log("info", "webview: a link to " + cutText(s.empty() ? url : s + ":", 64) + " was not opened");
    return true;
}

void WebViewSession::onUrl(const std::string& url) {
    std::lock_guard lock(mutex_);
    lastUrl_ = url;
}

void WebViewSession::onBridgeMessage(const std::string& data, const std::string& sourceUrl, bool mainFrame) {
    if (finished()) return;
    auto drop = [&](const std::string& why) {
        if (request_.log) request_.log("warn", "webview: a bridge message was dropped: " + why);
    };
    if (data.size() > kMaxDataBytes) return drop("it is over 1 MB");
    if (!mainFrame) return drop("it came from a frame inside the page");
    std::string source = sourceUrl;
    if (source.empty()) {
        std::lock_guard lock(mutex_);
        source = lastUrl_;
    }
    if (!request_.originAllowed(source)) return drop("the page (" + cutText(urlHost(source), 100) + ") is not on allowed_domains");
    json m;
    try {
        m = json::parse(data);
    } catch (const std::exception&) {
        return drop("it is not JSON");
    }
    if (!m.is_object() || !m.contains("n") || m["n"] != request_.nonce || !m.contains("t") || !m["t"].is_string())
        return drop("it does not come from the bridge");
    const std::string t = m["t"].get<std::string>();
    const json v = m.value("v", json());
    const std::string text = v.is_string() ? v.get<std::string>() : v.dump();
    if (t == "resolve") {
        WebViewOutcome out;
        out.ok = true;
        out.closedBy = "resolve";
        out.finalUrl = source;
        try {
            out.result = json::parse(text);
        } catch (const std::exception&) {
            out.result = text;   // not JSON: the text itself
        }
        finish(std::move(out));
    } else if (t == "reject") {
        WebViewOutcome out;
        out.code = "rejected";
        out.message = "webview: the page rejected: " + cutText(text, 2000);
        out.finalUrl = source;
        finish(std::move(out));
    } else if (t == "message") {
        bool kept = false;
        {
            std::lock_guard lock(mutex_);
            if (messages_.size() < kMaxMessages) {
                messages_.push_back(cutText(text, kMaxMessageBytes));
                kept = true;
            }
        }
        if (request_.log)
            request_.log("debug", std::string("webview message") + (kept ? "" : " (not kept, over 100)") + ": " + cutText(text, 500));
    } else if (t == "error") {
        if (request_.log) request_.log("warn", "webview: preload_js threw: " + cutText(text, 2000));
    } else {
        drop("unknown kind");
    }
}

void WebViewSession::onLoadFailed(const std::string& url, const std::string& why) {
    if (request_.options.visible) {
        if (request_.log) request_.log("info", "webview: " + cutText(urlHost(url), 100) + " did not load: " + cutText(why, 300));
        return;
    }
    WebViewOutcome out;
    out.code = "load_failed";
    out.message = "webview: " + cutText(url, 300) + " did not load: " + cutText(why, 300);
    out.finalUrl = url;
    finish(std::move(out));
}

void WebViewSession::onClosedByUser() {
    WebViewOutcome out;
    out.ok = true;
    out.closedBy = "user";
    finish(std::move(out));
}

void WebViewSession::onFailure(const std::string& code, const std::string& message) {
    WebViewOutcome out;
    out.code = code;
    out.message = message;
    finish(std::move(out));
}

void WebViewSession::onClosed() {
    {
        std::lock_guard lock(mutex_);
        closed_ = true;
        if (!outcome_) {
            WebViewOutcome out;
            out.code = "webview_interrupted";
            out.message = "webview: the view was closed before the page finished (the app went to the background?)";
            out.finalUrl = lastUrl_;
            outcome_ = std::move(out);
        }
    }
    changed_.notify_all();
}

void WebViewSession::setCloser(std::function<void()> closer) {
    {
        std::lock_guard lock(mutex_);
        closer_ = std::move(closer);
    }
    closeView();   // when the session already has its outcome
}

WebViewOutcome WebViewSession::wait(const YoutubeExplode::CancellationToken& ct, Clock::time_point until) {
    for (;;) {
        {
            std::unique_lock lock(mutex_);
            changed_.wait_for(lock, std::chrono::milliseconds(100), [&] { return outcome_.has_value(); });
            if (outcome_) break;
        }
        if (ct.isCancellationRequested()) {
            onFailure("cancelled", "webview: cancelled");
        } else if (Clock::now() >= until) {
            onFailure("timeout", "webview: no answer in time (timeout_ms or the plugin call's own limit)");
        }
    }
    closeView();
    // Hand the outcome back once the view is gone (an Android activity, a window): a few seconds at most.
    std::unique_lock lock(mutex_);
    if (closer_ || closeQueued_)
        changed_.wait_for(lock, std::chrono::seconds(5), [&] { return closed_; });
    return *outcome_;
}

std::vector<std::string> WebViewSession::messages() const {
    std::lock_guard lock(mutex_);
    return messages_;
}

// ---- the backend ----

void setWebViewBackend(std::shared_ptr<WebViewBackend> b) {
    std::lock_guard lock(backendMutex);
    backend = std::move(b);
}

std::shared_ptr<WebViewBackend> webViewBackend() {
    std::lock_guard lock(backendMutex);
    return backend;
}

} // namespace st::plugins
