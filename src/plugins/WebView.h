#pragma once
// host.webview (docs/DEVELOPMENT.md 3.99): a browser view a sync plugin opens for a sign-in (visible: a window / a
// full-screen panel the user signs in on) or a silent session refresh (hidden: never seen, gone as soon as it ends).
// This file is the part every platform shares; a WebViewBackend (plugins/PlatformWebView.h: WebKitGTK, WebView2, the
// Android activity's WebView) shows the view and reports what happens in it through a WebViewSession.
//
//   host.webview.open({url, visible, user_agent, viewport: {width, height}, preload_js, done_url_prefix, timeout_ms})
//     -> {closedBy: "resolve" | "done_url" | "user", finalUrl, result, messages}
//   host.webview.clearSession()  -> the plugin's cookies and site data are gone
//
// - `url` passes the same check as host.http.fetch (https, on allowed_domains, not this machine's network).
// - The document-start script (bridgeScript()) runs before the page's own scripts, in the top frame of pages whose
//   origin is on allowed_domains only (each platform's allow-list, and the script checks location itself): it defines
//   window.__shadetubeBridge {resolve(jsonString), reject(reason), postMessage(jsonString)} and then runs preload_js.
//   Its messages carry a random nonce of this open; a message without it, from a sub-frame or from an origin not on
//   allowed_domains is dropped. Navigation is never blocked (an SSO or a captcha on another site works), except to
//   schemes other than http(s) (intent:, file:...).
// - done_url_prefix: a navigation to a URL starting with it ends the view at once (the URL is not loaded): finalUrl.
// - Hidden views: timeout_ms defaults to 30 s; visible ones have none of their own. Both end at the plugin call's
//   deadline (login 10 min, syncBatch 2 min) and on cancel; the view is destroyed before the promise settles.
// - Errors: WebViewError's code (on the JavaScript Error as `code`): not_permitted (no "webview": true),
//   unsupported_platform, url_not_allowed, bad_options, busy, rejected (the page's reject), timeout, cancelled,
//   load_failed (a hidden view's page did not load), document_start_unsupported (Android's WebView can't run a
//   document-start script), webview_interrupted (the app went to the background / the view went away), failed.
// - Cookies and storage persist per plugin (desktop: a profile folder <plugins>/<id>/webview; Android: a WebView
//   profile "shadetube-plugin:<id>" where MULTI_PROFILE is supported, else the shared one).
#include "plugins/Manifest.h"

#include <YoutubeExplode/Common/Cancellation.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace st::plugins {

struct WebViewError : std::runtime_error {
    std::string code;
    WebViewError(std::string c, const std::string& what) : std::runtime_error(what), code(std::move(c)) {}
};

struct WebViewOptions {
    static constexpr std::chrono::milliseconds kHiddenTimeout{30000};
    static constexpr std::chrono::milliseconds kMaxTimeout{10 * 60 * 1000};
    static constexpr size_t kMaxPreloadBytes = size_t{256} << 10;

    std::string url;
    bool visible = true;
    std::string userAgent;                     // "" = the platform's own
    int viewportWidth = 0, viewportHeight = 0;   // CSS pixels; 0 = the platform's default size
    std::string preloadJs;
    std::string doneUrlPrefix;
    std::chrono::milliseconds timeout{0};      // 0 = none of its own (visible)

    // Throws WebViewError("bad_options").
    static WebViewOptions parse(const nlohmann::json& j);
};

// What a backend shows.
struct WebViewRequest {
    std::string pluginId;
    std::string title;                         // the window's title (the plugin's name)
    WebViewOptions options;
    std::vector<std::string> allowedDomains;   // the manifest's
    bool allowLocal = false;                   // tests: http and local addresses count as allowed origins
    std::string nonce;                         // random, per open
    std::filesystem::path profileDir;          // desktop: <plugins>/<id>/webview
    std::string profileName;                   // Android: "shadetube-plugin:<id>"
    // The plugin's log (Host::log): dropped bridge messages, preload_js errors, postMessage()s at debug. Any thread.
    std::function<void(const std::string& level, const std::string& text)> log;

    // Origin rules for the platform's allow-lists: "https://host", "https://*.suffix" (with allowLocal "http://..."
    // too). The document-start script and the bridge apply to these origins only.
    std::vector<std::string> originRules() const;
    // Whether a page at `url` may use the bridge (its origin is on allowed_domains).
    bool originAllowed(const std::string& url) const;
    // The document-start script: the bridge over `transport` (a JavaScript expression run at document start that
    // gives a function(string) posting to the host, or null when the platform's channel is missing), then preload_js.
    std::string bridgeScript(const std::string& transport) const;
};

struct WebViewOutcome {
    bool ok = false;
    std::string closedBy;   // ok: "resolve" | "done_url" | "user"
    std::string finalUrl;
    nlohmann::json result;  // resolve(): its JSON (or the text when it isn't JSON); else null
    std::string code, message;   // !ok
};

// One open view: the platform reports into it (UI thread), the plugin's call waits on it (its script thread).
class WebViewSession : public std::enable_shared_from_this<WebViewSession> {
public:
    static constexpr size_t kMaxMessages = 100;            // postMessage()s kept for the result (later ones: logged)
    static constexpr size_t kMaxMessageBytes = size_t{16} << 10;   // a longer message is cut
    static constexpr size_t kMaxDataBytes = size_t{1} << 20;       // a bridge message over this is dropped

    using Post = std::function<void(std::function<void()>)>;
    WebViewSession(WebViewRequest request, Post postToUi);

    const WebViewRequest& request() const { return request_; }

    // ---- the platform (UI thread) ----
    // The top frame is about to navigate (redirects included). true = stop it: done_url_prefix was reached (the view
    // ends) or the scheme is not http(s) / about / data / blob.
    bool onNavigation(const std::string& url);
    // The page's URL changed (a load committed): finalUrl when the view ends without a URL of its own.
    void onUrl(const std::string& url);
    // A bridge message. `sourceUrl`: the sender's URL / origin ("" when the platform does not say: the view's URL is
    // used), `mainFrame`: whether the top frame sent it.
    void onBridgeMessage(const std::string& data, const std::string& sourceUrl, bool mainFrame);
    // The top frame's page failed to load (hidden views end with load_failed; visible ones show the error page).
    void onLoadFailed(const std::string& url, const std::string& why);
    void onClosedByUser();
    void onFailure(const std::string& code, const std::string& message);
    // The view is gone (torn down by the closer, the activity, the user...). Ends the session if nothing else did.
    void onClosed();
    // How to tear the view down (UI thread; it must call onClosed() when done). Called once the session has an
    // outcome; set it as soon as the view exists.
    void setCloser(std::function<void()> closer);
    bool finished() const;

    // ---- the plugin's call ----
    // Waits for the outcome, ending the view at `until` (timeout) or on `ct` (cancelled); returns once the view is
    // closed (or after a few seconds when the platform never says so).
    WebViewOutcome wait(const YoutubeExplode::CancellationToken& ct, std::chrono::steady_clock::time_point until);
    std::vector<std::string> messages() const;

private:
    void finish(WebViewOutcome outcome);
    void closeView();   // with mutex_ NOT held

    WebViewRequest request_;
    Post post_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::optional<WebViewOutcome> outcome_;
    std::function<void()> closer_;
    bool closeQueued_ = false, closed_ = false;
    std::string lastUrl_;
    std::vector<std::string> messages_;
};

class WebViewBackend {
public:
    virtual ~WebViewBackend() = default;
    // UI thread. Shows the view; everything (failures included) is reported through the session.
    virtual void open(std::shared_ptr<WebViewSession> session) = 0;
    // UI thread. Clears the cookies and site data of the request's plugin; done("") or done(error message), any thread.
    virtual void clearSession(const WebViewRequest& request, std::function<void(std::string)> done) = 0;
};

// The app sets its platform's backend at start (none: host.webview fails with unsupported_platform). Any thread.
void setWebViewBackend(std::shared_ptr<WebViewBackend> backend);
std::shared_ptr<WebViewBackend> webViewBackend();

} // namespace st::plugins
