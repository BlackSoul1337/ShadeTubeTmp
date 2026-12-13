package io.github.shadesofdeath.shadetube;

// Keeps the app's process in the foreground while music plays (Media.java), with the media notification: Android
// stops background apps otherwise. Paused, it leaves the foreground and keeps the notification.
//
// Swiped away from the recent apps: playing, the music plays on (as Spotify and Android's own media apps do); paused,
// the app quits, notification and all. Paused and out of sight for 10 minutes, the notification and the service go,
// so Android may cache and freeze the idle process (a running service keeps it out of that state).

import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;

public class PlaybackService extends Service {
    private static PlaybackService running;
    private static final long IDLE_MS = 10 * 60 * 1000;
    private static final Handler main = new Handler(Looper.getMainLooper());
    private static final Runnable idle = PlaybackService::idleCheck;

    static void start(Context c) {
        main.removeCallbacks(idle);
        if (running != null) {
            running.foreground();
            return;
        }
        try {
            c.startForegroundService(new Intent(c, PlaybackService.class));
        } catch (RuntimeException e) {   // not allowed from the background (Android 12+): the next play from the app is
            android.util.Log.w("ShadeTube", "playback service not started: " + e);
        }
    }

    // Paused: out of the foreground, the notification stays (swipeable).
    static void background(Context c) {
        if (running == null) return;
        running.stopForeground(STOP_FOREGROUND_DETACH);
        main.removeCallbacks(idle);
        main.postDelayed(idle, IDLE_MS);
    }

    // The notification goes with the foreground; the service stays (Media.release: the session is made again).
    static void leaveForeground() {
        if (running != null) running.stopForeground(STOP_FOREGROUND_REMOVE);
    }

    private static void idleCheck() {
        if (running == null || Media.keepsPlaying()) return;
        if (MainActivity.visible) {   // the app is open: the notification stays while it is
            main.postDelayed(idle, IDLE_MS);
            return;
        }
        Media.clear(running.getApplicationContext());   // stops this service too
    }

    static void stop(Context c) {
        main.removeCallbacks(idle);
        if (running != null) {
            running.stopForeground(STOP_FOREGROUND_REMOVE);
            running.stopSelf();
        }
    }

    private void foreground() {
        if (Media.current == null) return;
        if (Build.VERSION.SDK_INT >= 29)
            startForeground(Media.NOTIFICATION_ID, Media.current, ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK);
        else
            startForeground(Media.NOTIFICATION_ID, Media.current);
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        running = this;
        foreground();
        return START_NOT_STICKY;
    }

    @Override
    public void onTaskRemoved(Intent rootIntent) {
        if (!Media.keepsPlaying()) {
            Media.clear(getApplicationContext());
            MainActivity.nativeQuitIfIdle();   // the app ends (its own quit), the process with it
        }
        super.onTaskRemoved(rootIntent);
    }

    @Override
    public void onDestroy() {
        running = null;
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
