package io.github.shadesofdeath.shadetube;

// host.webview on Android (src/app/PluginWebView_android.cpp, docs/DEVELOPMENT.md 3.99): one WebView a sync plugin
// opens for a sign-in (visible: a full-screen panel with its name and a close button, the page filling the rest whatever
// viewport says) or a silent session refresh (hidden: never seen, at the viewport's size). MainActivity holds the open one and forwards Back, onPause and onDestroy to it.
//
// - Permissions (WebChromeClient, both modes): protected media (DRM) granted to the https origins of
//   allowed_domains, every other request denied.
// - Settings (both modes): JavaScript, DOM storage, cookies and third-party cookies on (on the profile's CookieManager), no
//   X-Requested-With header (REQUESTED_WITH_HEADER_ALLOW_LIST, empty), and without the plugin's user_agent WebView's
//   own with its "; wv" marker taken out.
// - Profile: a WebView profile of the plugin's own ("shadetube-plugin:<id>", androidx.webkit MULTI_PROFILE): its
//   cookies, localStorage and cache persist and stay apart from other plugins and from the app's sign-in window. A
//   WebView without profiles uses the shared one (clearSession then expires the cookies of allowed_domains and deletes
//   the site data of their origins).
// - The bridge: the native side's document-start script (WebViewCompat.addDocumentStartJavaScript), posting to the
//   __shadetubeHost object of WebViewCompat.addWebMessageListener; both only on the origins of allowed_domains. The
//   listener says which origin and frame sent a message; the session checks both (and the nonce).
// - Navigation: every top-frame navigation (redirects too) goes to the session first: done_url_prefix ends the view and
//   is never loaded (a form POST to it is answered with an empty page), schemes other than http(s) / about / data /
//   blob are not opened. Pop-ups load in the same view (no multiple windows).
// - Hidden: alpha 0 at the viewport's size (in dp: the page's CSS pixels), in a holder that never takes touches, keys,
//   focus or accessibility; Back never reaches it. The app going to the background (onPause) destroys it: the plugin's
//   promise is rejected with webview_interrupted. A visible view stays while the user is in another app (a code from
//   an authenticator, a mail), and goes with the activity.
//
// Everything here runs on the UI thread; the natives may be called from any thread.

import android.app.Activity;
import android.graphics.Bitmap;
import android.graphics.Color;
import android.net.Uri;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.webkit.CookieManager;
import android.webkit.PermissionRequest;
import android.webkit.RenderProcessGoneDetail;
import android.webkit.WebChromeClient;
import android.webkit.WebResourceError;
import android.webkit.WebResourceRequest;
import android.webkit.WebResourceResponse;
import android.webkit.WebSettings;
import android.webkit.WebStorage;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

import androidx.webkit.Profile;
import androidx.webkit.ProfileStore;
import androidx.webkit.WebSettingsCompat;
import androidx.webkit.WebViewCompat;
import androidx.webkit.WebViewFeature;

import java.io.ByteArrayInputStream;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.Map;
import java.util.Set;

final class PluginWebView {
    // ---- into the native code (PluginWebView_android.cpp): `handle` is the open view's number there
    static native boolean nativeNavigation(long handle, String url);   // true: don't load it
    static native void nativeUrl(long handle, String url);
    static native void nativeMessage(long handle, String data, String origin, boolean mainFrame);
    static native void nativeLoadFailed(long handle, String url, String why);
    static native void nativeClosedByUser(long handle);
    static native void nativeFailure(long handle, String code, String message);
    static native void nativeClosed(long handle);   // the view is gone (always last)
    static native void nativeCleared(long token, String error);   // "" = done

    static final String HOST_OBJECT = "__shadetubeHost";

    final long handle;
    final boolean visible;
    final String profile;
    private final FrameLayout root;
    private final String doneUrlPrefix;
    private View panel;   // what is in root: the visible panel, or the hidden view's holder
    private WebView web;
    private volatile boolean closed;
    private boolean dead;   // the page's process went away: the WebView may only be destroyed

    private PluginWebView(FrameLayout root, long handle, boolean visible, String profile, String doneUrlPrefix) {
        this.root = root;
        this.handle = handle;
        this.visible = visible;
        this.profile = profile;
        this.doneUrlPrefix = doneUrlPrefix;
    }

    // Opens the view; null when it could not (the native side has been told: a failure, then nativeClosed).
    static PluginWebView open(Activity activity, FrameLayout root, int barColor, boolean resumed, long handle,
                              String title, String url, boolean visible, String userAgent, int width, int height,
                              String script, String[] rules, String profile, String doneUrlPrefix) {
        if (!visible && !resumed) {   // in the background: a hidden view would be destroyed at once anyway
            nativeClosed(handle);     // -> webview_interrupted
            return null;
        }
        if (!WebViewFeature.isFeatureSupported(WebViewFeature.DOCUMENT_START_SCRIPT)
                || !WebViewFeature.isFeatureSupported(WebViewFeature.WEB_MESSAGE_LISTENER)) {
            nativeFailure(handle, "document_start_unsupported",
                    "webview: this device's WebView cannot run a script at document start (update Android System WebView)");
            nativeClosed(handle);
            return null;
        }
        PluginWebView v = new PluginWebView(root, handle, visible, profile, doneUrlPrefix);
        try {
            v.create(activity, barColor, title, userAgent, width, height, script, new HashSet<>(Arrays.asList(rules)));
        } catch (RuntimeException e) {   // no WebView installed / being updated, a rule it refuses...
            nativeFailure(handle, "failed", "webview: Android's WebView could not open: " + e);
            v.close();
            return null;
        }
        v.web.loadUrl(url);
        return v;
    }

    private void create(Activity activity, int barColor, String title, String userAgent, int width, int height,
                        String script, Set<String> rules) {
        final float density = activity.getResources().getDisplayMetrics().density;
        web = new WebView(activity);
        CookieManager cookies = CookieManager.getInstance();
        if (WebViewFeature.isFeatureSupported(WebViewFeature.MULTI_PROFILE)) {
            Profile p = ProfileStore.getInstance().getOrCreateProfile(profile);
            WebViewCompat.setProfile(web, profile);   // before anything else is done with the view
            cookies = p.getCookieManager();            // the plugin's own jar, not the shared one
        }
        // Sign-in pages keep their state in cookies set from other sites too (an SSO host, a captcha's frame):
        // without third-party cookies they end on a generic error.
        cookies.setAcceptCookie(true);
        cookies.setAcceptThirdPartyCookies(web, true);
        WebSettings s = web.getSettings();
        s.setJavaScriptEnabled(true);
        s.setDomStorageEnabled(true);
        s.setAllowFileAccess(false);
        s.setAllowContentAccess(false);
        s.setGeolocationEnabled(false);
        s.setSupportMultipleWindows(false);   // target=_blank / window.open: in this view
        s.setJavaScriptCanOpenWindowsAutomatically(false);
        s.setMediaPlaybackRequiresUserGesture(true);
        s.setTextZoom(100);   // the page's own sizes, whatever the system font scale
        // The plugin's user agent, or WebView's own without its "; wv" marker (sign-in pages refuse a view they
        // recognize as embedded; the rest of the string is the real Chrome version of this device).
        if (!userAgent.isEmpty()) s.setUserAgentString(userAgent);
        else s.setUserAgentString(withoutWebViewMarker(s.getUserAgentString()));
        // X-Requested-With: by default WebView sends the app's package name to every site; to none here.
        if (WebViewFeature.isFeatureSupported(WebViewFeature.REQUESTED_WITH_HEADER_ALLOW_LIST)) {
            setRequestedWithAllowList(s, Collections.emptySet());
        }

        WebViewCompat.addWebMessageListener(web, HOST_OBJECT, rules, (view, message, origin, mainFrame, reply) -> {
            String data = message.getData();
            if (data != null && !closed) nativeMessage(handle, data, origin.toString(), mainFrame);
        });
        WebViewCompat.addDocumentStartJavaScript(web, script, rules);   // gone with the view

        web.setWebViewClient(new WebViewClient() {
            @Override
            public boolean shouldOverrideUrlLoading(WebView view, WebResourceRequest r) {
                if (!r.isForMainFrame()) return false;
                return closed || nativeNavigation(handle, r.getUrl().toString());
            }

            // Any thread. A done_url reached by a form POST (shouldOverrideUrlLoading is not asked for POSTs): the
            // request is never sent.
            @Override
            public WebResourceResponse shouldInterceptRequest(WebView view, WebResourceRequest r) {
                if (!r.isForMainFrame() || doneUrlPrefix.isEmpty()) return null;
                String u = r.getUrl().toString();
                if (!u.startsWith(doneUrlPrefix)) return null;
                if (!closed) nativeNavigation(handle, u);
                return new WebResourceResponse("text/plain", "utf-8", new ByteArrayInputStream(new byte[0]));
            }

            @Override
            public void onPageStarted(WebView view, String u, Bitmap favicon) {
                if (!closed) nativeUrl(handle, u);
            }

            @Override
            public void doUpdateVisitedHistory(WebView view, String u, boolean reload) {
                if (!closed) nativeUrl(handle, u);
            }

            @Override
            public void onReceivedError(WebView view, WebResourceRequest r, WebResourceError e) {
                if (!r.isForMainFrame() || closed) return;
                nativeLoadFailed(handle, r.getUrl().toString(), String.valueOf(e.getDescription()));
            }

            @Override
            public boolean onRenderProcessGone(WebView view, RenderProcessGoneDetail detail) {
                dead = true;
                if (!closed) nativeFailure(handle, "failed", "webview: the page's process stopped");
                return true;   // the app goes on; this WebView is destroyed by close()
            }
        });

        // Page permissions, in both modes: protected media (EME / DRM: a web player) for the https origins of
        // allowed_domains, and nothing else (no camera, microphone, MIDI) for anyone.
        final String[] origins = rules.toArray(new String[0]);
        web.setWebChromeClient(new WebChromeClient() {
            @Override
            public void onPermissionRequest(PermissionRequest r) {
                Uri origin = r.getOrigin();
                boolean allowed = !closed && origin != null && "https".equals(origin.getScheme())
                        && matches(origins, origin.toString());
                if (allowed && Arrays.asList(r.getResources()).contains(PermissionRequest.RESOURCE_PROTECTED_MEDIA_ID)) {
                    r.grant(new String[]{PermissionRequest.RESOURCE_PROTECTED_MEDIA_ID});
                } else {
                    r.deny();
                }
            }
        });

        if (visible) {
            LinearLayout box = new LinearLayout(activity);
            box.setOrientation(LinearLayout.VERTICAL);
            box.setBackgroundColor(barColor);
            LinearLayout bar = new LinearLayout(activity);
            bar.setGravity(Gravity.CENTER_VERTICAL);
            int pad = (int) (12 * density);
            bar.setPadding(pad, pad / 2, pad / 2, pad / 2);
            TextView label = new TextView(activity);
            label.setText(title);
            label.setTextSize(18);
            label.setTextColor(isLight(barColor) ? Color.BLACK : Color.WHITE);
            bar.addView(label, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
            Button close = new Button(activity);
            close.setText("✕");
            close.setOnClickListener(b -> {
                if (!closed) nativeClosedByUser(handle);
            });
            bar.addView(close);
            box.addView(bar);
            // The page fills everything under the bar: viewport is for a hidden view only (a phone's screen is the
            // sign-in page's viewport, as in a browser).
            box.addView(web, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1));
            panel = box;
            root.addView(box, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT));
        } else {
            final boolean sized = width > 0 && height > 0;
            final int w = sized ? Math.round(width * density) : ViewGroup.LayoutParams.MATCH_PARENT;
            final int h = sized ? Math.round(height * density) : ViewGroup.LayoutParams.MATCH_PARENT;
            // Laid out and attached (the page is not document.hidden and gets the viewport's size), never seen, and
            // nothing reaches it: touches go on to the app's surface below, keys and focus stay with the app.
            FrameLayout holder = new FrameLayout(activity) {
                @Override
                public boolean dispatchTouchEvent(MotionEvent e) {
                    return false;
                }

                @Override
                public boolean dispatchGenericMotionEvent(MotionEvent e) {
                    return false;
                }

                @Override
                public boolean dispatchKeyEvent(KeyEvent e) {
                    return false;
                }
            };
            holder.setAlpha(0f);
            holder.setClickable(false);
            holder.setFocusable(false);
            holder.setDescendantFocusability(ViewGroup.FOCUS_BLOCK_DESCENDANTS);
            holder.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO_HIDE_DESCENDANTS);
            web.setFocusable(false);
            web.setFocusableInTouchMode(false);
            web.setClickable(false);
            web.setLongClickable(false);
            holder.addView(web, new FrameLayout.LayoutParams(w, h, Gravity.TOP | Gravity.START));
            panel = holder;
            root.addView(holder, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT));
        }
    }

    // "Mozilla/5.0 (Linux; Android 15; X Build/AP3A; wv) AppleWebKit/..." -> "...Build/AP3A) AppleWebKit/...".
    static String withoutWebViewMarker(String ua) {
        return ua == null ? "" : ua.replace("; wv)", ")");
    }

    @SuppressWarnings("deprecation")   // still the only switch for the header on current WebViews
    private static void setRequestedWithAllowList(WebSettings s, Set<String> origins) {
        WebSettingsCompat.setRequestedWithHeaderOriginAllowList(s, origins);
    }

    // Back on a visible view: the page's history, then closing it (as the user).
    void back() {
        if (closed) return;
        if (!dead && web != null && web.canGoBack()) web.goBack();
        else nativeClosedByUser(handle);
    }

    // Tears the view down and tells the native side (nativeClosed: the session ends with webview_interrupted unless it
    // has an outcome already).
    void close() {
        if (!closed) {
            closed = true;
            if (panel != null) root.removeView(panel);
            if (web != null) {
                if (!dead) web.stopLoading();
                web.destroy();
                web = null;
            }
        }
        nativeClosed(handle);
    }

    // clearSession: the plugin's profile goes (or, while a view uses it, its cookies and site data); without profiles,
    // the cookies and site data of allowed_domains in the shared one.
    static void clear(String profile, String[] rules, boolean inUse, long token) {
        try {
            if (WebViewFeature.isFeatureSupported(WebViewFeature.MULTI_PROFILE)) {
                ProfileStore store = ProfileStore.getInstance();
                Profile p = store.getProfile(profile);
                if (p == null) {
                    nativeCleared(token, "");
                    return;
                }
                if (!inUse) {
                    try {
                        if (store.deleteProfile(profile)) {
                            nativeCleared(token, "");
                            return;
                        }
                    } catch (IllegalStateException e) {
                        // still held by a WebView: cleared in place below
                    }
                }
                p.getWebStorage().deleteAllData();
                final CookieManager cookies = p.getCookieManager();
                cookies.removeAllCookies(ok -> {
                    cookies.flush();
                    nativeCleared(token, "");
                });
                return;
            }
            clearShared(rules, token);
        } catch (RuntimeException e) {
            nativeCleared(token, "webview: Android's WebView could not clear the data: " + e);
        }
    }

    private static void clearShared(String[] rules, long token) {
        final CookieManager cookies = CookieManager.getInstance();
        for (String rule : rules) {   // "https://host" or "https://*.suffix"
            int at = rule.indexOf("://");
            if (at < 0) continue;
            String scheme = rule.substring(0, at);
            String host = rule.substring(at + 3);
            String base = host.startsWith("*.") ? host.substring(2) : host;
            String u = scheme + "://" + base + "/";
            String header = cookies.getCookie(u);
            if (header == null) continue;
            String secure = scheme.equals("https") ? "; Secure" : "";
            for (String part : header.split(";")) {
                String p = part.trim();
                int eq = p.indexOf('=');
                String name = eq < 0 ? p : p.substring(0, eq);
                if (name.isEmpty()) continue;
                cookies.setCookie(u, name + "=; Max-Age=0; Path=/" + secure);
                cookies.setCookie(u, name + "=; Max-Age=0; Path=/; Domain=" + base + secure);
            }
        }
        cookies.flush();
        WebStorage.getInstance().getOrigins(origins -> {
            if (origins != null) {
                for (Object o : ((Map<?, ?>) origins).keySet()) {
                    String origin = String.valueOf(o);
                    if (matches(rules, origin)) WebStorage.getInstance().deleteOrigin(origin);
                }
            }
            nativeCleared(token, "");
        });
    }

    // Whether an origin ("https://host[:port]") is one of the rules' ("https://host", "https://*.suffix").
    private static boolean matches(String[] rules, String origin) {
        Uri o = Uri.parse(origin);
        String scheme = o.getScheme(), host = o.getHost();
        if (scheme == null || host == null) return false;
        for (String rule : rules) {
            int at = rule.indexOf("://");
            if (at < 0 || !rule.substring(0, at).equals(scheme)) continue;
            String h = rule.substring(at + 3);
            if (h.startsWith("*.") ? host.endsWith(h.substring(1)) : host.equals(h)) return true;
        }
        return false;
    }

    private static boolean isLight(int argb) {
        return (Color.red(argb) * 299 + Color.green(argb) * 587 + Color.blue(argb) * 114) / 1000 > 140;
    }
}
