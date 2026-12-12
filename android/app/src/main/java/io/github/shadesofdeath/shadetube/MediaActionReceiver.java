package io.github.shadesofdeath.shadetube;

// The media notification's buttons on Android 10-12 (Media.java; 13+ uses the session's own controls), and its
// dismissal on all of them.

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;

public class MediaActionReceiver extends BroadcastReceiver {
    @Override
    public void onReceive(Context c, Intent intent) {
        final int button = intent.getIntExtra("button", Media.PAUSE);
        // Swiped away while paused: the session and the service go too, so nothing keeps the idle app awake.
        if (button == Media.DISMISSED) {
            if (!Media.keepsPlaying()) Media.clear(c.getApplicationContext());
            return;
        }
        MainActivity.nativeMediaButton(button);
    }
}
