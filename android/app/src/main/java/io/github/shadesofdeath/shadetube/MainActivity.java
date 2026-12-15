package io.github.shadesofdeath.shadetube;

// The Android shell around libshadetube.so (src/app/main_android.cpp): one activity whose SurfaceView shows the app's
// frames, inside the system bars and above the soft keyboard. It forwards the surface, touches, keys, typed text, the
// back gesture and opened links to the native code, and does what only Java can for it: the soft keyboard, the
// clipboard, links, haptics, the bar colors, the sign-in window (a WebView whose cookies are handed back) and a sync
// plugin's browser view (PluginWebView.java).
// The native side calls the public methods below from its own thread; anything touching views hops to the UI thread.

import android.app.Activity;
import android.app.PendingIntent;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageInstaller;
import android.content.res.Configuration;
import android.graphics.Color;
import android.hardware.display.DisplayManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.text.InputType;
import android.view.Choreographer;
import android.view.Display;
import android.view.Gravity;
import android.view.HapticFeedbackConstants;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.view.inputmethod.InputMethodManager;
import android.webkit.CookieManager;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

import androidx.webkit.WebViewFeature;

import java.io.File;
import java.io.FileInputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.Locale;

public class MainActivity extends Activity implements SurfaceHolder.Callback {
    static {
        System.loadLibrary("shadetube");
    }

    // ---- into the native code (main_android.cpp, LoginWindow_android.cpp)
    static volatile boolean visible;   // resumed (PlaybackService keeps the paused notification while the app is open)

    native void nativeStart(String filesDir, String cacheDir, String musicDir, String locale, float density);
    native void nativeSurface(Object surface, int width, int height);
    native void nativeSurfaceDestroyed();
    native void nativeForeground(boolean on);
    native void nativeRefreshRate(float hz);   // the display's refresh rate: frames are paced on it
    native boolean nativeVsync(long frameTimeNanos);   // a display refresh; true: keep reporting them
    native void nativeTouch(int action, float x, float y, long timeNs);
    native void nativeKey(int keyCode, int unicodeChar, int meta, boolean down);
    native void nativeCommitText(String text);
    native void nativeDeleteBefore(int before);
    native void nativeBack();
    // The soft keyboard came up / went away (Back, the launcher...) and how much of the surface it covers (pixels above
    // the surface's bottom edge, 0 when it is down).
    native void nativeImeVisible(boolean visible, int coverPx);
    native void nativeOpenLink(String link);
    static native void nativeLoginResult(String cookieHeader);
    static native void nativeQuitIfIdle();   // main_android.cpp: the app quits unless something plays
    static native void nativeMediaButton(int button);   // Smtc_android.cpp (Media.java's session and notification)
    // RecognizeUi.cpp: the answer to the microphone prompt (or the permission given in the system's settings since).
    static native void nativeMicPermission(boolean granted);
    // Smtc_android.cpp: music plays while the app may not show notifications (no media card, island or lock screen).
    static native void nativeNotificationsOff();
    static native void nativeMediaSeek(long positionMs);
    static native void nativeAudioRoute(boolean personal);   // AudioFocus_android.cpp (AudioRoute.java)
    static native void nativeFilesPicked(String[] paths);   // ui/Platform_android.cpp (filedialog::open); empty = cancelled

    private final Handler ui = new Handler(Looper.getMainLooper());
    private FrameLayout root;
    private AppView view;
    private View login;   // the login overlay while it is open
    private PluginWebView pluginView;   // a sync plugin's host.webview while one is open (PluginWebView.java)
    private int barColor = Color.BLACK;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        Window w = getWindow();
        if (Build.VERSION.SDK_INT >= 30) {
            w.setDecorFitsSystemWindows(false);
        } else {
            w.getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                    | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN);
        }
        w.setStatusBarColor(Color.TRANSPARENT);
        w.setNavigationBarColor(Color.TRANSPARENT);

        root = new FrameLayout(this);
        root.setBackgroundColor(barColor);
        view = new AppView(this);
        root.addView(view, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
        // The surface stays clear of the status bar, the navigation bar and a display cutout. The soft keyboard does
        // not resize it: a new surface size costs a frame of the old picture stretched to the new size (the search
        // field flashed larger when the keyboard went away), so the app lays out above the keyboard instead.
        root.setOnApplyWindowInsetsListener((v, insets) -> {
            int l, t, r, b, ime;
            boolean imeShown;
            if (Build.VERSION.SDK_INT >= 30) {
                android.graphics.Insets bars = insets.getInsets(WindowInsets.Type.systemBars()
                        | WindowInsets.Type.displayCutout());
                l = bars.left;
                t = bars.top;
                r = bars.right;
                b = bars.bottom;
                ime = Math.max(0, insets.getInsets(WindowInsets.Type.ime()).bottom - b);
                imeShown = insets.isVisible(WindowInsets.Type.ime());
            } else {
                l = insets.getSystemWindowInsetLeft();
                t = insets.getSystemWindowInsetTop();
                r = insets.getSystemWindowInsetRight();
                // The stable insets leave the keyboard out; the system window's bottom inset has it.
                b = Math.min(insets.getStableInsetBottom(), insets.getSystemWindowInsetBottom());
                ime = Math.max(0, insets.getSystemWindowInsetBottom() - b);
                // Android 10 has no ime() type: a bottom inset this tall is the keyboard (the navigation bar is
                // never near 15 % of the screen).
                imeShown = ime > getResources().getDisplayMetrics().heightPixels * 0.15f;
            }
            if (!imeShown) ime = 0;
            if (imeShown != imeVisible || ime != imeCover) {
                imeVisible = imeShown;
                imeCover = ime;
                nativeImeVisible(imeShown, ime);
            }
            v.setPadding(l, t, r, b);
            return insets;
        });
        setContentView(root);

        File music = getExternalFilesDir(Environment.DIRECTORY_MUSIC);
        Locale loc = getResources().getConfiguration().getLocales().get(0);
        String locale = loc.getLanguage() + (loc.getCountry().isEmpty() ? "" : "_" + loc.getCountry());
        AudioRoute.start(getApplicationContext());   // before the app: its watcher reads the route when it starts
        nativeStart(getFilesDir().getAbsolutePath(), getCacheDir().getAbsolutePath(),
                music != null ? music.getAbsolutePath() : "", locale, getResources().getDisplayMetrics().density);
        // The refresh rate, now and whenever it changes (60 <-> 90 / 120 Hz on many phones): frames are paced on it.
        preferFastestMode();
        reportRefreshRate();
        getSystemService(DisplayManager.class).registerDisplayListener(new DisplayManager.DisplayListener() {
            @Override public void onDisplayAdded(int id) {}
            @Override public void onDisplayRemoved(int id) {}
            @Override public void onDisplayChanged(int id) {
                if (id == Display.DEFAULT_DISPLAY) reportRefreshRate();
            }
        }, ui);
        handleIntent(getIntent());
    }

    // The display's fastest mode at its current resolution (120 Hz on the phones that have it): a phone that picks the
    // rate per app otherwise leaves one that draws itself at 60, and scrolling looks half as smooth as elsewhere.
    // Asked for only while the app animates (watchVsync) and dropped a moment after it stops: held all the time, the
    // vote keeps an adaptive (LTPO) panel at its top rate over a still page or Now Playing left open for an hour.
    private float fastestRate;
    private boolean fastVoted;
    private final Runnable dropFastRate = () -> setFastRefresh(false);

    private void setFastRefresh(boolean on) {
        if (on == fastVoted || fastestRate <= 0) return;
        fastVoted = on;
        WindowManager.LayoutParams lp = getWindow().getAttributes();
        lp.preferredRefreshRate = on ? fastestRate : 0;   // 0: no preference, the system picks
        getWindow().setAttributes(lp);
    }

    private void preferFastestMode() {
        Display d = getWindowManager().getDefaultDisplay();
        Display.Mode cur = d.getMode(), best = cur;
        for (Display.Mode m : d.getSupportedModes()) {
            if (m.getPhysicalWidth() == cur.getPhysicalWidth() && m.getPhysicalHeight() == cur.getPhysicalHeight() &&
                m.getRefreshRate() > best.getRefreshRate())
                best = m;
        }
        // The rate alone (not the mode id, which would also hold the display at today's resolution), voted for while
        // something moves (setFastRefresh).
        fastestRate = best.getRefreshRate() > cur.getRefreshRate() ? best.getRefreshRate() : 0;
    }

    private void reportRefreshRate() {
        nativeRefreshRate(getWindowManager().getDefaultDisplay().getRefreshRate());
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        handleIntent(intent);
    }

    // A link to open: a VIEW intent's URI, or the text of a share (the first URL in it).
    private void handleIntent(Intent intent) {
        if (intent == null) return;
        String link = null;
        if (Intent.ACTION_VIEW.equals(intent.getAction()) && intent.getData() != null) {
            link = intent.getData().toString();
        } else if (Intent.ACTION_SEND.equals(intent.getAction())) {
            String text = intent.getStringExtra(Intent.EXTRA_TEXT);
            if (text != null) {
                for (String word : text.split("\\s+")) {
                    if (word.startsWith("http://") || word.startsWith("https://")) {
                        link = word;
                        break;
                    }
                }
            }
        }
        if (link != null) nativeOpenLink(link);
    }

    @Override
    protected void onResume() {
        super.onResume();
        visible = true;
        nativeForeground(true);
        // Back from the system's settings with a permission given there: the waiting feature goes on by itself.
        if (micDenied && hasMicPermission()) {
            micDenied = false;
            nativeMicPermission(true);
        }
        if (notificationsBlocked && notificationsAllowed()) {
            notificationsBlocked = false;
            Media.refresh(getApplicationContext());
        }
    }

    private boolean micDenied;              // UI thread: the microphone prompt was answered no
    private boolean notificationsBlocked;   // UI thread: a song played with notifications off

    @Override
    public void onRequestPermissionsResult(int code, String[] permissions, int[] results) {
        super.onRequestPermissionsResult(code, permissions, results);
        final boolean granted = results.length > 0 && results[0] == android.content.pm.PackageManager.PERMISSION_GRANTED;
        if (code == 2) {
            micDenied = !granted;
            nativeMicPermission(granted);
        } else if (code == 3 && granted) {
            // Given while a song plays: its notification was dropped without the permission, post it again now (the
            // shade's player, the lock screen, Origin Island), not at the next track.
            Media.refresh(getApplicationContext());
        }
    }

    private boolean notificationsAllowed() {
        return getSystemService(android.app.NotificationManager.class).areNotificationsEnabled();
    }

    @Override
    protected void onPause() {
        visible = false;
        // A plugin's hidden view never outlives the app's place on screen (the plugin gets webview_interrupted).
        if (pluginView != null && !pluginView.visible) closePluginView();
        nativeForeground(false);
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        if (pluginView != null) closePluginView();
        super.onDestroy();
    }

    @Override
    @SuppressWarnings("deprecation")
    public void onBackPressed() {
        if (pluginView != null && pluginView.visible) {   // a hidden one never takes Back
            pluginView.back();
            return;
        }
        if (login != null) {
            WebView web = login.findViewWithTag("web");
            if (web != null && web.canGoBack()) web.goBack();
            else endLogin(null);
            return;
        }
        nativeBack();
    }

    @Override
    public void onConfigurationChanged(Configuration c) {
        super.onConfigurationChanged(c);
        root.requestApplyInsets();
    }

    // ---- SurfaceHolder.Callback

    @Override
    public void surfaceCreated(SurfaceHolder h) {}

    @Override
    public void surfaceChanged(SurfaceHolder h, int format, int width, int height) {
        nativeSurface(h.getSurface(), width, height);
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder h) {
        nativeSurfaceDestroyed();
    }

    // ---- called by the native code (any thread)

    private volatile boolean keyboardWanted;
    private boolean imeVisible;   // UI thread: the soft keyboard as the window's insets last showed it
    private int imeCover;         // UI thread: the surface pixels it covers (nativeImeVisible's)
    private volatile boolean imeSearch;   // the focused field searches: the keyboard's Enter key is a search key

    public void setImeSearch(boolean search) {
        imeSearch = search;
    }

    // Back from another window (a permission prompt, the launcher, the island...), Android brings back the keyboard it
    // had, or shows one for the focused text editor: the app's own state wins. The input method may come up a moment
    // after the focus, so the hide is repeated once it has had time to.
    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (!hasFocus) return;
        askNotifications();   // the first start asks, before any song (the prompt over playing music was easy to miss)
        showKeyboard(keyboardWanted);
        if (!keyboardWanted) ui.postDelayed(() -> { if (!keyboardWanted) hideKeyboard(); }, 250);
    }

    private void hideKeyboard() {
        InputMethodManager imm = (InputMethodManager) getSystemService(Context.INPUT_METHOD_SERVICE);
        imm.hideSoftInputFromWindow(view.getWindowToken(), 0);
        if (Build.VERSION.SDK_INT >= 30) {
            android.view.WindowInsetsController c = getWindow().getInsetsController();
            if (c != null) c.hide(WindowInsets.Type.ime());
        }
    }

    public void showKeyboard(boolean show) {
        keyboardWanted = show;
        ui.post(() -> {
            InputMethodManager imm = (InputMethodManager) getSystemService(Context.INPUT_METHOD_SERVICE);
            if (show) {
                view.requestFocus();
                imm.restartInput(view);
                imm.showSoftInput(view, 0);
            } else {
                hideKeyboard();
            }
        });
    }

    public void setClipboard(String text) {
        ui.post(() -> {
            ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
            cm.setPrimaryClip(ClipData.newPlainText("ShadeTube", text));
        });
    }

    public String getClipboard() {
        ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
        ClipData clip = cm.getPrimaryClip();
        if (clip == null || clip.getItemCount() == 0) return "";
        CharSequence t = clip.getItemAt(0).coerceToText(this);
        return t != null ? t.toString() : "";
    }

    public void openUrl(String url) {
        ui.post(() -> {
            try {
                startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(url)).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
            } catch (Exception e) {
                android.util.Log.w("ShadeTube", "no app opens " + url);
            }
        });
    }

    // ---- the in-app update (app/Updater.cpp): the release APK into a package-installer session. The system asks the
    // user ("Update this app?"; the first time it asks to allow installs from ShadeTube), checks the signature against
    // the installed app's and replaces the app. Its answers go to InstallReceiver (not exported). Called on a native
    // worker thread; returns "" or the error.

    public String installApk(String path) {
        PackageInstaller installer = getPackageManager().getPackageInstaller();
        int id = -1;
        try {
            PackageInstaller.SessionParams params = new PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL);
            params.setAppPackageName(getPackageName());
            File apk = new File(path);
            params.setSize(apk.length());
            id = installer.createSession(params);
            try (PackageInstaller.Session session = installer.openSession(id)) {
                try (InputStream in = new FileInputStream(apk); OutputStream out = session.openWrite("base.apk", 0, apk.length())) {
                    byte[] buffer = new byte[1 << 16];
                    for (int n; (n = in.read(buffer)) > 0;) out.write(buffer, 0, n);
                    session.fsync(out);
                }
                // Explicit (the receiver by class); mutable, so the installer can add its status (Android 12+).
                Intent status = new Intent(this, InstallReceiver.class);
                int flags = PendingIntent.FLAG_UPDATE_CURRENT | (Build.VERSION.SDK_INT >= 31 ? PendingIntent.FLAG_MUTABLE : 0);
                session.commit(PendingIntent.getBroadcast(this, id, status, flags).getIntentSender());
            }
            return "";
        } catch (Exception e) {
            if (id >= 0) installer.abandonSession(id);
            android.util.Log.w("ShadeTube", "update install", e);
            return e.getMessage() != null ? e.getMessage() : e.toString();
        }
    }


    public void haptic() {
        ui.post(() -> view.performHapticFeedback(HapticFeedbackConstants.LONG_PRESS));
    }

    // A swipe passed the point where letting go acts (a track row to the queue, the mini player to the next song).
    public void hapticTick() {
        // GESTURE_THRESHOLD_ACTIVATE (23, Android 14) by value: the build may compile against an older android.jar.
        final int kind = Build.VERSION.SDK_INT >= 34 ? 23 : HapticFeedbackConstants.CLOCK_TICK;
        ui.post(() -> view.performHapticFeedback(kind));
    }

    // ui/Platform_android.cpp (filedialog::open): the system's document picker. Every kind of file is offered, since
    // pickers and senders label CSV, M3U and JSON files inconsistently (often as plain bytes); the importers read the
    // contents themselves. The picked documents are copied into the cache (the native code reads paths, not
    // content:// URIs) and their copies reported to nativeFilesPicked, an empty list when nothing was picked.
    private static final int PICK_FILES = 7;
    private static final long PICK_MAX_BYTES = 1L << 30;   // a Spotify export with its history stays well under this

    public void pickFiles(boolean multiple) {
        ui.post(() -> {
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*");
            if (multiple) i.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
            try {
                startActivityForResult(i, PICK_FILES);
            } catch (Exception e) {   // no document picker on this device
                android.util.Log.w("ShadeTube", "file picker", e);
                nativeFilesPicked(new String[0]);
            }
        });
    }

    @Override
    protected void onActivityResult(int code, int result, Intent data) {
        super.onActivityResult(code, result, data);
        if (code != PICK_FILES) return;
        final java.util.ArrayList<Uri> uris = new java.util.ArrayList<>();
        if (result == RESULT_OK && data != null) {
            ClipData clip = data.getClipData();
            if (clip != null) {
                for (int k = 0; k < clip.getItemCount(); k++) if (clip.getItemAt(k).getUri() != null) uris.add(clip.getItemAt(k).getUri());
            } else if (data.getData() != null) {
                uris.add(data.getData());
            }
        }
        final android.content.ContentResolver resolver = getContentResolver();
        final File dir = new File(getCacheDir(), "picked");
        new Thread(() -> nativeFilesPicked(copyPicked(resolver, uris, dir)), "pick").start();
    }

    // Each document into dir/<n>/<its name> (the last pick's copies are removed first). A document that can't be read
    // or is too large is left out.
    private static String[] copyPicked(android.content.ContentResolver resolver, java.util.List<Uri> uris, File dir) {
        deleteTree(dir);
        java.util.ArrayList<String> out = new java.util.ArrayList<>();
        for (int n = 0; n < uris.size(); n++) {
            Uri uri = uris.get(n);
            File folder = new File(dir, Integer.toString(n));
            File file = new File(folder, displayName(resolver, uri, n));
            boolean ok = false;
            if (folder.mkdirs() || folder.isDirectory()) {
                try (InputStream in = resolver.openInputStream(uri); OutputStream os = new java.io.FileOutputStream(file)) {
                    if (in != null) {
                        byte[] buf = new byte[1 << 16];
                        long total = 0;
                        int r;
                        ok = true;
                        while ((r = in.read(buf)) > 0) {
                            total += r;
                            if (total > PICK_MAX_BYTES) { ok = false; break; }
                            os.write(buf, 0, r);
                        }
                    }
                } catch (Exception e) {
                    android.util.Log.w("ShadeTube", "picked file", e);
                    ok = false;
                }
            }
            if (ok) out.add(file.getAbsolutePath());
            else file.delete();
        }
        return out.toArray(new String[0]);
    }

    private static String displayName(android.content.ContentResolver resolver, Uri uri, int n) {
        String name = null;
        try (android.database.Cursor c = resolver.query(uri, new String[] {android.provider.OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToFirst() && !c.isNull(0)) name = c.getString(0);
        } catch (Exception e) {
            android.util.Log.w("ShadeTube", "picked file name", e);
        }
        if (name != null) name = name.replace('/', '_').replace('\\', '_').replace('\0', '_').trim();
        if (name == null || name.isEmpty() || name.equals(".") || name.equals("..")) name = "file" + n;
        return name;
    }

    private static void deleteTree(File f) {
        File[] children = f.listFiles();
        if (children != null) for (File c : children) deleteTree(c);
        f.delete();
    }

    // src/recognize/Capture_android.cpp: song recognition listens through the microphone.
    public boolean hasMicPermission() {
        return checkSelfPermission(android.Manifest.permission.RECORD_AUDIO) == android.content.pm.PackageManager.PERMISSION_GRANTED;
    }

    public void requestMicPermission() {
        runOnUiThread(() -> requestPermissions(new String[] {android.Manifest.permission.RECORD_AUDIO}, 2));
    }

    // A phone (the compact layout from the start): its narrow side under 600 dp.
    public boolean isPhone() {
        return getResources().getConfiguration().smallestScreenWidthDp < 600;
    }

    // The system's font size setting (Settings > Display > Font size): 1 is the default.
    public String fontScale() {
        return Float.toString(getResources().getConfiguration().fontScale);
    }

    public boolean isNightMode() {
        return (getResources().getConfiguration().uiMode & Configuration.UI_MODE_NIGHT_MASK)
                == Configuration.UI_MODE_NIGHT_YES;
    }

    // The theme's base color around the surface (behind the system bars), and the bars' icons dark on a light theme.
    @SuppressWarnings("deprecation")
    public void setBarColor(int argb, boolean light) {
        ui.post(() -> {
            barColor = argb;
            root.setBackgroundColor(argb);
            if (Build.VERSION.SDK_INT >= 30) {
                WindowInsetsController c = getWindow().getInsetsController();
                if (c != null) {
                    int mask = WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS
                            | WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
                    c.setSystemBarsAppearance(light ? mask : 0, mask);
                }
            } else {
                View d = getWindow().getDecorView();
                int f = d.getSystemUiVisibility();
                int lightFlags = View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR | View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR;
                d.setSystemUiVisibility(light ? f | lightFlags : f & ~lightFlags);
            }
        });
    }

    // Display refreshes for the app's frame times, while it animates: the app asks (watchVsync, from its own thread),
    // Choreographer reports each refresh until the app has had nothing to animate for a moment. Idle: no callbacks,
    // and a second later no vote for the fastest refresh rate either.
    private boolean vsyncPosted;
    private final Choreographer.FrameCallback vsyncCallback = new Choreographer.FrameCallback() {
        @Override
        public void doFrame(long frameTimeNanos) {
            vsyncPosted = false;
            if (nativeVsync(frameTimeNanos)) {
                vsyncPosted = true;
                Choreographer.getInstance().postFrameCallback(this);
            } else {
                ui.postDelayed(dropFastRate, 1000);
            }
        }
    };

    public void watchVsync(boolean on) {
        if (!on) return;
        runOnUiThread(() -> {
            ui.removeCallbacks(dropFastRate);
            setFastRefresh(true);
            if (vsyncPosted) return;
            vsyncPosted = true;
            Choreographer.getInstance().postFrameCallback(vsyncCallback);
        });
    }

    // Full screen (the visualizer, karaoke): the system bars hide until swiped in.
    @SuppressWarnings("deprecation")
    public void setImmersive(boolean on) {
        ui.post(() -> {
            if (Build.VERSION.SDK_INT >= 30) {
                WindowInsetsController c = getWindow().getInsetsController();
                if (c == null) return;
                if (on) {
                    c.hide(WindowInsets.Type.systemBars());
                    c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                } else {
                    c.show(WindowInsets.Type.systemBars());
                }
            }
        });
    }

    public void moveToBack() {
        ui.post(() -> moveTaskToBack(true));
    }

    // The media session (Smtc_android.cpp -> Media.java).
    public void mediaUpdate(String title, String artist, String album, String coverPath, boolean playing, long positionMs,
                            long durationMs, boolean canPrev, boolean canNext) {
        final Context app = getApplicationContext();
        ui.post(() -> {
            if (playing) {
                final boolean askedBefore = Build.VERSION.SDK_INT < 33
                        || getSharedPreferences("shadetube", MODE_PRIVATE).getBoolean("notificationsAsked", false);
                askNotifications();
                // Asked before and turned down (or turned off in the system's settings): the app says once a run what
                // that costs and where to turn them on; the next resume with them on posts the notification.
                if (askedBefore && !notificationsBlocked && !notificationsAllowed()) {
                    notificationsBlocked = true;
                    nativeNotificationsOff();
                }
            }
            Media.update(app, title, artist, album, coverPath, playing, positionMs, durationMs, canPrev, canNext);
        });
    }

    // The system's settings page for this app (a permission turned down for good: the prompt no longer shows).
    public void openAppSettings() {
        ui.post(() -> openSettings(new Intent(android.provider.Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                Uri.fromParts("package", getPackageName(), null))));
    }

    // The system's notification settings for this app.
    public void openNotificationSettings() {
        ui.post(() -> {
            Intent i = Build.VERSION.SDK_INT >= 26
                    ? new Intent(android.provider.Settings.ACTION_APP_NOTIFICATION_SETTINGS)
                            .putExtra(android.provider.Settings.EXTRA_APP_PACKAGE, getPackageName())
                    : new Intent(android.provider.Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                            Uri.fromParts("package", getPackageName(), null));
            openSettings(i);
        });
    }

    private void openSettings(Intent i) {
        try {
            startActivity(i);
        } catch (RuntimeException e) {   // an OEM build without that page: the app's details page
            try {
                startActivity(new Intent(android.provider.Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                        Uri.fromParts("package", getPackageName(), null)));
            } catch (RuntimeException ignored) {
            }
        }
    }

    // Android 13+: an app shows notifications only with the user's permission. The media notification is what the
    // shade's player, the lock screen and OEM music cards (vivo's control center, Origin Island) are built from, and some
    // OEM systems hide it without the permission, so the app asks for it once, when it first comes on screen (and, for
    // an install that never asked, when a song first plays): an answer (or a dismissed dialog) is kept, and the
    // system's settings can still change it later.
    private void askNotifications() {
        if (Build.VERSION.SDK_INT < 33 || !hasWindowFocus()) return;   // not from the background or over a dialog
        final android.content.SharedPreferences prefs = getSharedPreferences("shadetube", MODE_PRIVATE);
        if (prefs.getBoolean("notificationsAsked", false)) return;
        final String perm = "android.permission.POST_NOTIFICATIONS";
        if (checkSelfPermission(perm) == android.content.pm.PackageManager.PERMISSION_GRANTED) return;
        prefs.edit().putBoolean("notificationsAsked", true).apply();
        requestPermissions(new String[] {perm}, 3);
    }

    public void mediaClear() {
        final Context app = getApplicationContext();
        ui.post(() -> Media.clear(app));
    }

    public void finishAndExit() {
        ui.post(this::finishAndRemoveTask);
    }

    // ---- the login (LoginWindow_android.cpp)

    private String loginCookieUrl;
    private String[] loginRequired;

    public void startLogin(String title, String startUrl, String cookieUrl, String[] required) {
        ui.post(() -> {
            if (login != null) endLogin(null);
            loginCookieUrl = cookieUrl;
            loginRequired = required;
            CookieManager cookies = CookieManager.getInstance();
            cookies.removeAllCookies(null);   // a new sign-in, whoever signed in before

            LinearLayout panel = new LinearLayout(this);
            panel.setOrientation(LinearLayout.VERTICAL);
            panel.setBackgroundColor(barColor);
            LinearLayout bar = new LinearLayout(this);
            bar.setGravity(Gravity.CENTER_VERTICAL);
            int pad = (int) (12 * getResources().getDisplayMetrics().density);
            bar.setPadding(pad, pad / 2, pad / 2, pad / 2);
            TextView label = new TextView(this);
            label.setText(title);
            label.setTextSize(18);
            label.setTextColor(isLight(barColor) ? Color.BLACK : Color.WHITE);
            bar.addView(label, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
            Button close = new Button(this);
            close.setText("✕");
            close.setOnClickListener(b -> endLogin(null));
            bar.addView(close);
            panel.addView(bar);

            WebView web = new WebView(this);
            web.setTag("web");
            web.getSettings().setJavaScriptEnabled(true);
            web.getSettings().setDomStorageEnabled(true);
            web.setWebViewClient(new WebViewClient() {
                @Override
                public void onPageFinished(WebView v, String url) {
                    checkLogin();
                }
            });
            panel.addView(web, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1));
            login = panel;
            root.addView(panel, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT));
            web.loadUrl(startUrl);
            pollLogin();
        });
    }

    private void pollLogin() {
        ui.postDelayed(() -> {
            if (login == null) return;
            checkLogin();
            pollLogin();
        }, 1000);
    }

    private void checkLogin() {
        if (login == null) return;
        String header = CookieManager.getInstance().getCookie(loginCookieUrl);
        if (header == null) return;
        for (String name : loginRequired) {
            boolean found = false;
            for (String part : header.split(";")) {
                String p = part.trim();
                int eq = p.indexOf('=');
                if (eq > 0 && p.substring(0, eq).equals(name) && eq + 1 < p.length()) found = true;
            }
            if (!found) return;
        }
        endLogin(header);
    }

    private void endLogin(String header) {
        if (login == null) return;
        View panel = login;
        login = null;
        root.removeView(panel);
        WebView web = panel.findViewWithTag("web");
        if (web != null) web.destroy();
        nativeLoginResult(header);
    }

    // ---- a sync plugin's host.webview (PluginWebView_android.cpp, PluginWebView.java); one at a time

    public void pluginWebViewOpen(long handle, String title, String url, boolean show, String userAgent, int width,
                                  int height, String script, String[] rules, String profile, String doneUrlPrefix) {
        ui.post(() -> {
            if (pluginView != null) closePluginView();
            pluginView = PluginWebView.open(this, root, barColor, visible, handle, title, url, show, userAgent, width,
                    height, script, rules, profile, doneUrlPrefix);
        });
    }

    public void pluginWebViewClose(long handle) {
        ui.post(() -> {
            if (pluginView != null && pluginView.handle == handle) closePluginView();
            else PluginWebView.nativeClosed(handle);   // gone already: the native side ignores a second report
        });
    }

    // A sign-out: a view still open on the plugin's profile (or, without profiles, any plugin view: they share one jar)
    // is destroyed first, so the profile can be deleted and no page writes a cookie back while it is emptied.
    public void pluginWebViewClear(String profile, String[] rules, long token) {
        ui.post(() -> {
            if (pluginView != null && (pluginView.profile.equals(profile)
                    || !WebViewFeature.isFeatureSupported(WebViewFeature.MULTI_PROFILE)))
                closePluginView();
            PluginWebView.clear(profile, rules, false, token);
        });
    }

    private void closePluginView() {
        PluginWebView v = pluginView;
        pluginView = null;
        v.close();
    }

    private static boolean isLight(int argb) {
        return (Color.red(argb) * 299 + Color.green(argb) * 587 + Color.blue(argb) * 114) / 1000 > 140;
    }

    // ---- the app's surface: touches, keys and the input method

    final class AppView extends SurfaceView {
        private int composing;   // characters of the input method's composing text already typed

        AppView(Context c) {
            super(c);
            getHolder().addCallback(MainActivity.this);
            setFocusable(true);
            setFocusableInTouchMode(true);
        }

        @Override
        public boolean onTouchEvent(MotionEvent e) {
            int action = e.getActionMasked();
            // The first finger only (a second one is ignored); ACTION_POINTER_UP of the first is its release.
            if (action == MotionEvent.ACTION_POINTER_DOWN) return true;
            if (action == MotionEvent.ACTION_POINTER_UP) {
                if (e.getActionIndex() != 0) return true;
                action = MotionEvent.ACTION_UP;
            }
            if (action > MotionEvent.ACTION_CANCEL) return true;
            // Each point with the time the screen sampled it (not when it reached us): the release speed of a scroll
            // comes from these, and a batch of points delivered at once would otherwise look like one instant.
            final boolean nanos = Build.VERSION.SDK_INT >= 34;
            if (action == MotionEvent.ACTION_MOVE) {
                for (int i = 0; i < e.getHistorySize(); ++i)
                    nativeTouch(action, e.getHistoricalX(0, i), e.getHistoricalY(0, i),
                            nanos ? e.getHistoricalEventTimeNanos(i) : e.getHistoricalEventTime(i) * 1_000_000L);
            }
            nativeTouch(action, e.getX(0), e.getY(0), nanos ? e.getEventTimeNanos() : e.getEventTime() * 1_000_000L);
            return true;
        }

        private boolean forward(int keyCode, KeyEvent e, boolean down) {
            switch (keyCode) {
            case KeyEvent.KEYCODE_BACK:
            case KeyEvent.KEYCODE_VOLUME_UP:
            case KeyEvent.KEYCODE_VOLUME_DOWN:
            case KeyEvent.KEYCODE_VOLUME_MUTE:
            case KeyEvent.KEYCODE_HOME:
                return false;   // the system's
            default:
                nativeKey(keyCode, e.getUnicodeChar(e.getMetaState()), e.getMetaState(), down);
                return true;
            }
        }

        @Override
        public boolean onKeyDown(int keyCode, KeyEvent e) {
            return forward(keyCode, e, true) || super.onKeyDown(keyCode, e);
        }

        @Override
        public boolean onKeyUp(int keyCode, KeyEvent e) {
            return forward(keyCode, e, false) || super.onKeyUp(keyCode, e);
        }

        @Override
        public boolean onCheckIsTextEditor() {
            return keyboardWanted;   // only while a text field has the focus: else Android may bring up a keyboard by itself
        }

        // The app keeps the text: the input method's composing text is typed as it changes (replaced each time),
        // committed text is typed, its backspace deletes before the caret.
        @Override
        public InputConnection onCreateInputConnection(EditorInfo info) {
            info.inputType = InputType.TYPE_CLASS_TEXT;
            info.imeOptions = (imeSearch ? EditorInfo.IME_ACTION_SEARCH : EditorInfo.IME_ACTION_DONE)
                    | EditorInfo.IME_FLAG_NO_EXTRACT_UI
                    | EditorInfo.IME_FLAG_NO_FULLSCREEN;
            composing = 0;
            return new BaseInputConnection(this, false) {
                private void replaceComposing(CharSequence text) {
                    if (composing > 0) nativeDeleteBefore(composing);
                    if (text.length() > 0) nativeCommitText(text.toString());
                }

                @Override
                public boolean commitText(CharSequence text, int newCursorPosition) {
                    replaceComposing(text);
                    composing = 0;
                    return true;
                }

                @Override
                public boolean setComposingText(CharSequence text, int newCursorPosition) {
                    replaceComposing(text);
                    composing = text.length();
                    return true;
                }

                @Override
                public boolean finishComposingText() {
                    composing = 0;
                    return true;
                }

                @Override
                public boolean deleteSurroundingText(int before, int after) {
                    if (composing > 0) {
                        int n = Math.min(before, composing);
                        composing -= n;
                    }
                    if (before > 0) nativeDeleteBefore(before);
                    return true;
                }

                @Override
                public boolean sendKeyEvent(KeyEvent e) {
                    boolean down = e.getAction() == KeyEvent.ACTION_DOWN;
                    if (e.getAction() == KeyEvent.ACTION_DOWN || e.getAction() == KeyEvent.ACTION_UP)
                        nativeKey(e.getKeyCode(), e.getUnicodeChar(e.getMetaState()), e.getMetaState(), down);
                    return true;
                }

                @Override
                public boolean performEditorAction(int actionCode) {
                    nativeKey(KeyEvent.KEYCODE_ENTER, 0, 0, true);
                    nativeKey(KeyEvent.KEYCODE_ENTER, 0, 0, false);
                    return true;
                }
            };
        }
    }
}
