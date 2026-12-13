// PluginWebView on Android: host.webview in the activity's WebView (app/PluginWebView.h, PluginWebView.java).
//
// The native side numbers each open view and keeps its session; the activity shows it (pluginWebViewOpen), tears it
// down when the session ends (pluginWebViewClose) and reports what happens in it through PluginWebView's natives,
// which go straight to the session (it is thread-safe: shouldInterceptRequest asks from WebView's own threads). The
// bridge posts to the __shadetubeHost object of androidx.webkit's addWebMessageListener, which says which origin and
// frame sent a message.
#include "app/PluginWebView.h"

#include "core/Android.h"

#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace st::app {
namespace {

using plugins::WebViewRequest;
using plugins::WebViewSession;

// The transport the bridge script posts with (WebViewRequest::bridgeScript), taken at document start.
constexpr const char* kTransport =
    "window.__shadetubeHost && typeof window.__shadetubeHost.postMessage === \"function\""
    " ? (function (h) { return function (s) { h.postMessage(s); }; })(window.__shadetubeHost) : null";

std::mutex g_mutex;
std::map<jlong, std::shared_ptr<WebViewSession>> g_open;        // by handle
std::map<jlong, std::function<void(std::string)>> g_clears;     // by token
jlong g_next = 1;

std::shared_ptr<WebViewSession> find(jlong handle) {
    std::lock_guard lock(g_mutex);
    auto it = g_open.find(handle);
    return it == g_open.end() ? nullptr : it->second;
}

std::shared_ptr<WebViewSession> take(jlong handle) {
    std::lock_guard lock(g_mutex);
    auto it = g_open.find(handle);
    if (it == g_open.end()) return nullptr;
    auto session = std::move(it->second);
    g_open.erase(it);
    return session;
}

jobjectArray stringArray(JNIEnv* e, const std::vector<std::string>& items) {
    jclass stringClass = e->FindClass("java/lang/String");
    jobjectArray a = e->NewObjectArray(static_cast<jsize>(items.size()), stringClass, nullptr);
    for (size_t i = 0; i < items.size(); ++i) {
        jstring s = android::newString(e, items[i]);
        e->SetObjectArrayElement(a, static_cast<jsize>(i), s);
        e->DeleteLocalRef(s);
    }
    e->DeleteLocalRef(stringClass);
    return a;
}

class Backend final : public plugins::WebViewBackend {
public:
    void open(std::shared_ptr<WebViewSession> session) override {
        JNIEnv* e = android::env();
        if (!e || !android::activity()) {
            session->onClosed();   // no activity to show it in: webview_interrupted
            return;
        }
        jlong handle;
        {
            std::lock_guard lock(g_mutex);
            handle = g_next++;
            g_open[handle] = session;
        }
        session->setCloser([handle] {
            if (android::activity()) android::callVoid("pluginWebViewClose", "(J)V", handle);
            else if (auto s = take(handle)) s->onClosed();
        });

        const WebViewRequest& r = session->request();
        const plugins::WebViewOptions& o = r.options;
        jstring title = android::newString(e, r.title);
        jstring url = android::newString(e, o.url);
        jstring userAgent = android::newString(e, o.userAgent);
        jstring script = android::newString(e, r.bridgeScript(kTransport));
        jobjectArray rules = stringArray(e, r.originRules());
        jstring profile = android::newString(e, r.profileName);
        jstring done = android::newString(e, o.doneUrlPrefix);
        android::callVoid("pluginWebViewOpen",
                          "(JLjava/lang/String;Ljava/lang/String;ZLjava/lang/String;IILjava/lang/String;"
                          "[Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
                          handle, title, url, static_cast<jboolean>(o.visible ? JNI_TRUE : JNI_FALSE), userAgent,
                          static_cast<jint>(o.viewportWidth), static_cast<jint>(o.viewportHeight), script, rules,
                          profile, done);
        for (jobject ref : {static_cast<jobject>(title), static_cast<jobject>(url), static_cast<jobject>(userAgent),
                            static_cast<jobject>(script), static_cast<jobject>(rules), static_cast<jobject>(profile),
                            static_cast<jobject>(done)})
            e->DeleteLocalRef(ref);
    }

    void clearSession(const WebViewRequest& r, std::function<void(std::string)> done) override {
        JNIEnv* e = android::env();
        if (!e || !android::activity()) {
            done("webview: the app's window is not there");
            return;
        }
        jlong token;
        {
            std::lock_guard lock(g_mutex);
            token = g_next++;
            g_clears[token] = std::move(done);
        }
        jstring profile = android::newString(e, r.profileName);
        jobjectArray rules = stringArray(e, r.originRules());
        android::callVoid("pluginWebViewClear", "(Ljava/lang/String;[Ljava/lang/String;J)V", profile, rules, token);
        e->DeleteLocalRef(profile);
        e->DeleteLocalRef(rules);
    }
};

} // namespace

std::shared_ptr<plugins::WebViewBackend> makePluginWebView(std::function<void*()>) {
    return std::make_shared<Backend>();
}

} // namespace st::app

// ---- PluginWebView.java's natives (any thread)

using st::app::find;
using st::app::take;

#define ST_PLUGIN_WEBVIEW(name) Java_io_github_shadesofdeath_shadetube_PluginWebView_##name

extern "C" JNIEXPORT jboolean JNICALL ST_PLUGIN_WEBVIEW(nativeNavigation)(JNIEnv* env, jclass, jlong handle, jstring url) {
    auto s = find(handle);
    if (!s) return JNI_TRUE;   // the view is going away: nothing more loads
    return s->onNavigation(st::android::toUtf8(env, url)) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL ST_PLUGIN_WEBVIEW(nativeUrl)(JNIEnv* env, jclass, jlong handle, jstring url) {
    if (auto s = find(handle)) s->onUrl(st::android::toUtf8(env, url));
}

extern "C" JNIEXPORT void JNICALL ST_PLUGIN_WEBVIEW(nativeMessage)(JNIEnv* env, jclass, jlong handle, jstring data,
                                                                  jstring origin, jboolean mainFrame) {
    if (auto s = find(handle)) {
        // "null" (an opaque origin) is no page's: the session drops it as not on allowed_domains.
        s->onBridgeMessage(st::android::toUtf8(env, data), st::android::toUtf8(env, origin), mainFrame == JNI_TRUE);
    }
}

extern "C" JNIEXPORT void JNICALL ST_PLUGIN_WEBVIEW(nativeLoadFailed)(JNIEnv* env, jclass, jlong handle, jstring url,
                                                                     jstring why) {
    if (auto s = find(handle)) s->onLoadFailed(st::android::toUtf8(env, url), st::android::toUtf8(env, why));
}

extern "C" JNIEXPORT void JNICALL ST_PLUGIN_WEBVIEW(nativeClosedByUser)(JNIEnv*, jclass, jlong handle) {
    if (auto s = find(handle)) s->onClosedByUser();
}

extern "C" JNIEXPORT void JNICALL ST_PLUGIN_WEBVIEW(nativeFailure)(JNIEnv* env, jclass, jlong handle, jstring code,
                                                                  jstring message) {
    if (auto s = find(handle)) s->onFailure(st::android::toUtf8(env, code), st::android::toUtf8(env, message));
}

extern "C" JNIEXPORT void JNICALL ST_PLUGIN_WEBVIEW(nativeClosed)(JNIEnv*, jclass, jlong handle) {
    if (auto s = take(handle)) s->onClosed();
}

extern "C" JNIEXPORT void JNICALL ST_PLUGIN_WEBVIEW(nativeCleared)(JNIEnv* env, jclass, jlong token, jstring error) {
    std::function<void(std::string)> done;
    {
        std::lock_guard lock(st::app::g_mutex);
        auto it = st::app::g_clears.find(token);
        if (it == st::app::g_clears.end()) return;
        done = std::move(it->second);
        st::app::g_clears.erase(it);
    }
    if (done) done(error ? st::android::toUtf8(env, error) : std::string());
}
