#pragma once
// What a sync plugin's `host` object reaches (docs/DEVELOPMENT.md 3.99): one Host per plugin, used on the plugin's
// script thread (src/plugins/Runtime) and by the settings page (logs).
//
//   host.log(level, message)            -> LogBuffer (the last kMaxEntries lines, shown on the plugin's page);
//                                          warn / error also go to the app's log, tagged with the plugin's id
//   host.storage.get / set / remove     -> Store's storage.json of the plugin (JSON values, 4 MB in all)
//   host.storage.getSettings()          -> the settings page's values, secrets opened
//   host.storage.getSecret / setSecret / removeSecret -> Store's secrets.json, sealed with core/Secret
//   (host.storage.* are synchronous: they return the value itself, and `await` on them works as well)
//   host.http.fetch(request)            -> http::sendLimited: every URL, the first and each redirect, must be https and
//                                          on the manifest's allowed_domains, and not this machine or its network
//   host.crypto.*                       -> core/Crypto
//   host.webview.open / clearSession    -> plugins/WebView (manifest "webview": true; one view open at a time)
// HostOptions::allowLocal (tests; also SHADETUBE_PLUGIN_ALLOW_LOCAL=1 in a Debug build, ignored in a release build) lets
// plain http and local addresses through; allowed_domains still applies. Without it the address every connection
// actually reaches is checked too (http::Limits::allowAddress), not only the name's lookup: DNS rebinding.
// A plugin call's cancel() (Runtime) stops a host.http.fetch under way at any stage (http::sendLimited's `ct`).
#include "plugins/Manifest.h"

#include <YoutubeExplode/Common/Cancellation.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace st::plugins {

class Store;

struct LogEntry {
    int64_t timeMs = 0;
    std::string level;   // "debug" | "info" | "warn" | "error"
    std::string text;
};

class LogBuffer {
public:
    static constexpr size_t kMaxEntries = 500;
    static constexpr size_t kMaxText = 4000;   // a longer line is cut
    void add(std::string_view level, std::string_view text);
    std::vector<LogEntry> entries() const;
    void clear();

private:
    mutable std::mutex mutex_;
    std::deque<LogEntry> entries_;
};

struct HostOptions {
    bool allowLocal = false;
    size_t maxResponseBytes = size_t{8} << 20;
    std::chrono::milliseconds defaultTimeout{30000};
    std::chrono::milliseconds maxTimeout{120000};
    // How host.webview reaches the UI thread; empty = Dispatcher::post (tests give their own).
    std::function<void(std::function<void()>)> postToUi;
};

// host.http.fetch / storage failures: the message the plugin's promise is rejected with.
struct HostError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class Host {
public:
    Host(Store& store, Manifest manifest, std::shared_ptr<LogBuffer> logs, HostOptions options = {});

    const Manifest& manifest() const { return manifest_; }
    LogBuffer& logs() { return *logs_; }
    Store& store() { return store_; }

    void log(std::string_view level, std::string_view text);

    nlohmann::json storageGet(const std::string& key);
    void storageSet(const std::string& key, const nlohmann::json& value);
    void storageRemove(const std::string& key);
    nlohmann::json settings();
    std::optional<std::string> secretGet(const std::string& key);
    void secretSet(const std::string& key, const std::string& value);
    void secretRemove(const std::string& key);

    // request: {url, method?, headers?: {name: value}, body?: string, json?: any, body_base64?: string,
    //           timeout_ms?, response_encoding?: "text" | "base64"}
    // result:  {status, url (the one that answered), headers: {lowercase name: value}, body | body_base64}
    // `latest` caps the timeout (the plugin call's own deadline). Throws HostError.
    nlohmann::json fetch(const nlohmann::json& request, const YoutubeExplode::CancellationToken& ct,
                         std::chrono::steady_clock::time_point latest = std::chrono::steady_clock::time_point::max());

    // Whether host.http.fetch may send a request to `url`; `why` gets the reason when not. Blocks on a name lookup.
    bool urlAllowed(const std::string& url, std::string* why = nullptr) const;
    bool allowLocal() const;

    // host.webview.open(options) -> {closedBy, finalUrl, result, messages} (plugins/WebView.h); waits on the calling
    // (script) thread until the view is closed, `latest` at the most. Throws WebViewError, whose code the plugin gets.
    nlohmann::json webviewOpen(const nlohmann::json& options, const YoutubeExplode::CancellationToken& ct,
                               std::chrono::steady_clock::time_point latest = std::chrono::steady_clock::time_point::max());
    // host.webview.clearSession(): the plugin's cookies and site data. Throws WebViewError.
    void webviewClear(const YoutubeExplode::CancellationToken& ct);

private:
    Store& store_;
    Manifest manifest_;
    std::shared_ptr<LogBuffer> logs_;
    HostOptions options_;
};

} // namespace st::plugins
