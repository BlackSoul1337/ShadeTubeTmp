// PluginWebView on Linux: host.webview in a GTK window with a WebKitGTK 6.0 view (app/PluginWebView.h).
//
// - Profile: a WebKitNetworkSession of the plugin's own in <plugins>/<id>/webview/{data,cache} (cookies in
//   data/cookies.sqlite), with the app's proxy.
// - The bridge: a document-start user script for the top frame of pages on allowed_domains (WebKit's allow-list, and
//   the script checks location itself) posting to the "shadetube" script message handler. WebKit does not say which
//   page sent a message, so the view's URL is the source and the per-open nonce (WebViewRequest::bridgeScript) is what
//   tells the bridge from anything else a page could post there.
// - Navigation: decide-policy hands every navigation (redirects too) to the session: done_url_prefix ends the view,
//   other schemes than http(s) / about / data / blob are not opened. Pop-ups load in the same view.
// - Hidden views: see app/PluginWebView.h (shown at opacity 0 with no input region; a view never shown has a 0x0
//   viewport and throttled timers in WebKitGTK).
#include "app/PluginWebView.h"
#include "app/WebKitProxy_linux.h"

#include "core/Log.h"

#include <gtk/gtk.h>
#include <webkit/webkit.h>
#ifdef GDK_WINDOWING_X11
#include <gdk/x11/gdkx.h>
#endif

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace st::app {
namespace {

using plugins::WebViewRequest;
using plugins::WebViewSession;

// The transport the bridge script posts with (WebViewRequest::bridgeScript).
constexpr const char* kTransport =
    "window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.shadetube"
    " ? (function (h) { return function (s) { h.postMessage(s); }; })(window.webkit.messageHandlers.shadetube) : null";

// WebKit's allow-list patterns for the request's origins ("https://host/*", "https://*.suffix/*").
std::vector<std::string> allowPatterns(const WebViewRequest& r) {
    std::vector<std::string> out;
    for (const std::string& origin : r.originRules()) out.push_back(origin + "/*");
    return out;
}

// Cookies kept on disk in the profile (a network session keeps them in memory unless told).
void keepCookies(WebKitNetworkSession* network, const WebViewRequest& r) {
    webkit_cookie_manager_set_persistent_storage(webkit_network_session_get_cookie_manager(network),
                                                 (r.profileDir / "data" / "cookies.sqlite").c_str(),
                                                 WEBKIT_COOKIE_PERSISTENT_STORAGE_SQLITE);
}

// One open view. Self-owning: the session's closer tears it down and frees it.
class View {
public:
    static void open(GtkWindow* parent, std::shared_ptr<WebViewSession> session) {
        auto* self = new View(parent, std::move(session));
        if (!self->create()) {
            self->session_->onFailure("failed", "webview: WebKitGTK could not open a view");
            self->teardown();
        }
    }

private:
    View(GtkWindow* parent, std::shared_ptr<WebViewSession> session) : parent_(parent), session_(std::move(session)) {
        if (parent_) g_object_add_weak_pointer(G_OBJECT(parent_), reinterpret_cast<gpointer*>(&parent_));
    }
    ~View() {
        if (parent_) g_object_remove_weak_pointer(G_OBJECT(parent_), reinterpret_cast<gpointer*>(&parent_));
    }

    const WebViewRequest& request() const { return session_->request(); }

    bool create() {
        const WebViewRequest& r = request();
        const plugins::WebViewOptions& o = r.options;
        std::error_code ec;
        std::filesystem::create_directories(r.profileDir / "data", ec);
        std::filesystem::create_directories(r.profileDir / "cache", ec);
        network_ = webkit_network_session_new((r.profileDir / "data").c_str(), (r.profileDir / "cache").c_str());
        if (!network_) return false;
        keepCookies(network_, r);
        applyWebKitProxy(network_);

        content_ = webkit_user_content_manager_new();
        webkit_user_content_manager_register_script_message_handler(content_, "shadetube", nullptr);
        g_signal_connect(content_, "script-message-received::shadetube",
                         G_CALLBACK(+[](WebKitUserContentManager*, JSCValue* value, gpointer p) {
                             auto* self = static_cast<View*>(p);
                             gchar* text = jsc_value_is_string(value) ? jsc_value_to_string(value) : nullptr;
                             // "": the view's URL is the source (WebKit does not say which page posted); the script
                             // runs in the top frame only, and the nonce rules out anything else.
                             if (text) self->session_->onBridgeMessage(text, self->currentUrl(), true);
                             g_free(text);
                         }),
                         this);
        const std::vector<std::string> patterns = allowPatterns(r);
        std::vector<const char*> allow;
        for (const std::string& p : patterns) allow.push_back(p.c_str());
        allow.push_back(nullptr);
        const std::string script = r.bridgeScript(kTransport);
        WebKitUserScript* us = webkit_user_script_new(script.c_str(), WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
                                                      WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, allow.data(), nullptr);
        webkit_user_content_manager_add_script(content_, us);
        webkit_user_script_unref(us);

        view_ = WEBKIT_WEB_VIEW(
            g_object_new(WEBKIT_TYPE_WEB_VIEW, "network-session", network_, "user-content-manager", content_, nullptr));
        g_object_ref_sink(view_);
        WebKitSettings* settings = webkit_web_view_get_settings(view_);
        if (!o.userAgent.empty()) webkit_settings_set_user_agent(settings, o.userAgent.c_str());
        webkit_settings_set_javascript_can_open_windows_automatically(settings, FALSE);
        g_signal_connect(view_, "decide-policy",
                         G_CALLBACK(+[](WebKitWebView*, WebKitPolicyDecision* d, WebKitPolicyDecisionType type, gpointer p) -> gboolean {
                             if (type != WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION &&
                                 type != WEBKIT_POLICY_DECISION_TYPE_NEW_WINDOW_ACTION)
                                 return FALSE;
                             WebKitNavigationAction* a =
                                 webkit_navigation_policy_decision_get_navigation_action(WEBKIT_NAVIGATION_POLICY_DECISION(d));
                             WebKitURIRequest* req = a ? webkit_navigation_action_get_request(a) : nullptr;
                             const char* uri = req ? webkit_uri_request_get_uri(req) : nullptr;
                             if (uri && static_cast<View*>(p)->session_->onNavigation(uri)) {
                                 webkit_policy_decision_ignore(d);
                                 return TRUE;
                             }
                             return FALSE;
                         }),
                         this);
        // A pop-up (a sign-in with another site) loads in this same view; no second window.
        g_signal_connect(view_, "create", G_CALLBACK(+[](WebKitWebView* v, WebKitNavigationAction* a, gpointer) -> GtkWidget* {
                             if (WebKitURIRequest* req = webkit_navigation_action_get_request(a)) webkit_web_view_load_request(v, req);
                             return nullptr;
                         }),
                         nullptr);
        g_signal_connect(view_, "notify::uri", G_CALLBACK(+[](GObject*, GParamSpec*, gpointer p) {
                             auto* self = static_cast<View*>(p);
                             self->session_->onUrl(self->currentUrl());
                         }),
                         this);
        g_signal_connect(view_, "load-failed",
                         G_CALLBACK(+[](WebKitWebView*, WebKitLoadEvent, gchar* uri, GError* error, gpointer p) -> gboolean {
                             // A navigation we stopped (done_url, a scheme) or one that replaced another.
                             if (error && (error->domain == WEBKIT_POLICY_ERROR ||
                                           g_error_matches(error, WEBKIT_NETWORK_ERROR, WEBKIT_NETWORK_ERROR_CANCELLED)))
                                 return FALSE;
                             static_cast<View*>(p)->session_->onLoadFailed(uri ? uri : "", error ? error->message : "");
                             return FALSE;   // a visible view shows WebKit's error page
                         }),
                         this);
        g_signal_connect(view_, "web-process-terminated",
                         G_CALLBACK(+[](WebKitWebView*, WebKitWebProcessTerminationReason, gpointer p) {
                             static_cast<View*>(p)->session_->onFailure("failed", "webview: the page's process stopped");
                         }),
                         this);

        window_ = GTK_WINDOW(gtk_window_new());
        g_object_ref(window_);   // ours until teardown (gtk_window_destroy drops GTK's own reference)
        gtk_window_set_title(window_, r.title.c_str());
        gtk_window_set_child(window_, GTK_WIDGET(view_));
        if (parent_) gtk_window_set_transient_for(window_, parent_);
        if (o.visible) {
            gtk_window_set_default_size(window_, o.viewportWidth ? o.viewportWidth : 520, o.viewportHeight ? o.viewportHeight : 760);
            if (parent_) {
                gtk_window_set_modal(window_, TRUE);
                gtk_window_set_destroy_with_parent(window_, TRUE);
            }
        } else {
            gtk_window_set_default_size(window_, o.viewportWidth ? o.viewportWidth : 1024, o.viewportHeight ? o.viewportHeight : 768);
            gtk_window_set_decorated(window_, FALSE);
            gtk_window_set_resizable(window_, FALSE);
            gtk_widget_set_opacity(GTK_WIDGET(window_), 0.0);
            gtk_widget_set_can_target(GTK_WIDGET(window_), FALSE);
            gtk_widget_set_can_focus(GTK_WIDGET(window_), FALSE);
            gtk_widget_set_focusable(GTK_WIDGET(view_), FALSE);
            g_signal_connect(window_, "realize", G_CALLBACK(+[](GtkWidget* w, gpointer) {
                                 GdkSurface* surface = gtk_native_get_surface(GTK_NATIVE(w));
                                 if (!surface) return;
                                 cairo_region_t* none = cairo_region_create();
                                 gdk_surface_set_input_region(surface, none);   // clicks go through it
                                 cairo_region_destroy(none);
#ifdef GDK_WINDOWING_X11
                                 G_GNUC_BEGIN_IGNORE_DEPRECATIONS
                                 if (GDK_IS_X11_SURFACE(surface)) {
                                     gdk_x11_surface_set_skip_taskbar_hint(surface, TRUE);
                                     gdk_x11_surface_set_skip_pager_hint(surface, TRUE);
                                 }
                                 G_GNUC_END_IGNORE_DEPRECATIONS
#endif
                             }),
                             nullptr);
        }
        g_signal_connect(window_, "close-request", G_CALLBACK(+[](GtkWindow*, gpointer p) -> gboolean {
                             static_cast<View*>(p)->session_->onClosedByUser();
                             return TRUE;   // the closer destroys it
                         }),
                         this);
        g_signal_connect(window_, "destroy", G_CALLBACK(+[](GtkWidget*, gpointer p) {
                             auto* self = static_cast<View*>(p);
                             if (!self->tearingDown_) self->session_->onClosedByUser();   // its parent went away
                         }),
                         this);
        session_->setCloser([this] { teardown(); });
        gtk_window_present(window_);
        if (!o.visible && parent_) {
            // The unseen window must not keep the keyboard: give it back to the app window once it is mapped.
            auto* ref = g_new0(GWeakRef, 1);
            g_weak_ref_init(ref, parent_);
            g_timeout_add_once(200, +[](gpointer p) {
                auto* ref = static_cast<GWeakRef*>(p);
                if (GObject* w = static_cast<GObject*>(g_weak_ref_get(ref))) {
                    gtk_window_present(GTK_WINDOW(w));
                    g_object_unref(w);
                }
                g_weak_ref_clear(ref);
                g_free(ref);
            }, ref);
        }
        webkit_web_view_load_uri(view_, r.options.url.c_str());
        return true;
    }

    std::string currentUrl() const {
        const char* uri = view_ ? webkit_web_view_get_uri(view_) : nullptr;
        return uri ? uri : "";
    }

    // The UI thread, outside any signal of ours (the session posts the closer).
    void teardown() {
        tearingDown_ = true;
        if (content_) {
            g_signal_handlers_disconnect_by_data(content_, this);
            webkit_user_content_manager_unregister_script_message_handler(content_, "shadetube", nullptr);
            webkit_user_content_manager_remove_all_scripts(content_);
        }
        if (view_) {
            webkit_web_view_stop_loading(view_);
            g_signal_handlers_disconnect_by_data(view_, this);
        }
        if (window_) {
            g_signal_handlers_disconnect_by_data(window_, this);
            gtk_window_destroy(window_);
            g_object_unref(window_);
            window_ = nullptr;
        }
        if (view_) g_object_unref(view_);
        view_ = nullptr;
        if (content_) g_object_unref(content_);
        content_ = nullptr;
        if (network_) g_object_unref(network_);
        network_ = nullptr;
        if (parent_ && request().options.visible) gtk_window_present(parent_);
        auto session = std::move(session_);
        delete this;
        session->onClosed();
    }

    GtkWindow* parent_ = nullptr;   // weak
    std::shared_ptr<WebViewSession> session_;
    WebKitNetworkSession* network_ = nullptr;
    WebKitUserContentManager* content_ = nullptr;
    WebKitWebView* view_ = nullptr;
    GtkWindow* window_ = nullptr;
    bool tearingDown_ = false;
};

class Backend : public plugins::WebViewBackend {
public:
    explicit Backend(std::function<void*()> parent) : parent_(std::move(parent)) {}

    void open(std::shared_ptr<WebViewSession> session) override {
        void* p = parent_ ? parent_() : nullptr;
        View::open(p && GTK_IS_WINDOW(p) ? GTK_WINDOW(p) : nullptr, std::move(session));
    }

    void clearSession(const WebViewRequest& r, std::function<void(std::string)> done) override {
        std::error_code ec;
        if (!std::filesystem::exists(r.profileDir / "data", ec)) return done("");
        WebKitNetworkSession* network =
            webkit_network_session_new((r.profileDir / "data").c_str(), (r.profileDir / "cache").c_str());
        if (!network) return done("WebKitGTK could not open the profile");
        keepCookies(network, r);
        struct Pending {
            WebKitNetworkSession* network;
            std::function<void(std::string)> done;
        };
        webkit_website_data_manager_clear(
            webkit_network_session_get_website_data_manager(network), WEBKIT_WEBSITE_DATA_ALL, 0, nullptr,
            [](GObject* src, GAsyncResult* res, gpointer p) {
                auto* pending = static_cast<Pending*>(p);
                GError* error = nullptr;
                webkit_website_data_manager_clear_finish(WEBKIT_WEBSITE_DATA_MANAGER(src), res, &error);
                const std::string why = error ? error->message : "";
                if (error) g_error_free(error);
                auto done = std::move(pending->done);
                g_object_unref(pending->network);
                delete pending;
                done(why);
            },
            new Pending{network, std::move(done)});
    }

private:
    std::function<void*()> parent_;
};

} // namespace

std::shared_ptr<plugins::WebViewBackend> makePluginWebView(std::function<void*()> parentWindow) {
    return std::make_shared<Backend>(std::move(parentWindow));
}

} // namespace st::app
