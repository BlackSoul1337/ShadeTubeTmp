package io.github.shadesofdeath.shadetube;

// The app's media session (src/app/Smtc_android.cpp): the media notification, the lock screen, headset / Bluetooth
// buttons and Android's media controls. Process-wide (static): the music outlives the activity. While something plays,
// PlaybackService stays in the foreground with the notification so Android lets the app play on in the background.
// Audio focus too: playing takes it (other players pause), a call pauses until it ends, another player starting stops
// this one. Every method runs on the main thread.

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.drawable.Icon;
import android.media.AudioAttributes;
import android.media.AudioFocusRequest;
import android.media.AudioManager;
import android.media.MediaMetadata;
import android.media.session.MediaSession;
import android.media.session.PlaybackState;
import android.os.Handler;
import android.os.Looper;


final class Media {
    static final int NOTIFICATION_ID = 1;
    static final String CHANNEL = "playback";
    // MainActivity.nativeMediaButton's buttons (Smtc::Button's order).
    static final int PLAY = 0, PAUSE = 1, NEXT = 2, PREVIOUS = 3, STOP = 4;
    static final int DISMISSED = 100;   // the paused notification was swiped away (MediaActionReceiver; no native button)

    private static final Handler main = new Handler(Looper.getMainLooper());
    // What the native output plays (MiniaudioOutput.cpp sets the same on its AAudio stream).
    private static final AudioAttributes MEDIA = new AudioAttributes.Builder()
            .setUsage(AudioAttributes.USAGE_MEDIA)
            .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
            .build();
    private static MediaSession session;
    // The session (and its notification) came up while Android didn't let the app post notifications. Some OEM systems
    // (vivo's Origin Island and control center) then never list it, even after the permission is given and the
    // notification posted again: only a session made afresh shows, as after a restart of the app (update, refresh).
    private static boolean madeWithoutNotifications;
    private static String metaKey = "", coverFile = "";
    private static Bitmap cover;
    private static String title = "", artist = "", album = "";
    private static long duration;
    private static boolean playing, canPrev, canNext;
    static Notification current;   // the notification PlaybackService shows

    // Audio focus: Android's turn-taking between players, calls and voice prompts.
    private static AudioManager audio;
    private static AudioFocusRequest focusRequest;
    private static boolean hasFocus;
    private static boolean resumeOnGain;   // paused for a call / a voice prompt: plays again when it is over

    private Media() {}

    // Playing, or paused for a call / a voice prompt and to play on afterwards.
    static boolean keepsPlaying() {
        return playing || resumeOnGain;
    }

    static void update(Context c, String t, String a, String album, String coverPath, boolean play, long pos, long dur,
                       boolean prev, boolean next) {
        if (madeWithoutNotifications && allowed(c)) release(c);   // made afresh below, now with the permission
        ensure(c);
        if (play && !playing) resumeOnGain = false;   // playing again (the user, or the resume itself)
        if (play && !hasFocus && !requestFocus()) {
            MainActivity.nativeMediaButton(PAUSE);   // a call is going on: no music over it
            play = false;
        }
        title = t;
        artist = a;
        playing = play;
        canPrev = prev;
        canNext = next;
        // The cover is a local file (Smtc_android.cpp fetches it); it may arrive after the track's first update. For the
        // same track a better file (the download replacing the image cache's copy) keeps the picture shown until the new
        // one is decoded; another track never shows the previous one's.
        final String key = t + '\u001f' + a + '\u001f' + album + '\u001f' + dur;
        final boolean coverChanged = !coverPath.equals(coverFile);
        final boolean trackChanged = !key.equals(metaKey);
        if (coverChanged) {
            coverFile = coverPath;
            if (trackChanged || coverPath.isEmpty()) cover = null;
        }
        Media.album = album;
        duration = dur;
        if (trackChanged || coverChanged) {
            metaKey = key;
            setMetadata();
            if (coverChanged && !coverPath.isEmpty()) loadCover(c, coverPath);
        }
        long actions = PlaybackState.ACTION_PLAY | PlaybackState.ACTION_PAUSE | PlaybackState.ACTION_PLAY_PAUSE
                | PlaybackState.ACTION_SEEK_TO | PlaybackState.ACTION_STOP;
        if (prev) actions |= PlaybackState.ACTION_SKIP_TO_PREVIOUS;
        if (next) actions |= PlaybackState.ACTION_SKIP_TO_NEXT;
        session.setPlaybackState(new PlaybackState.Builder()
                .setActions(actions)
                .setState(play ? PlaybackState.STATE_PLAYING : PlaybackState.STATE_PAUSED, pos, play ? 1f : 0f)
                .build());
        session.setActive(true);
        notify(c);
    }

    // The permission to post notifications was just given: the session, the service and the notification start again
    // from scratch with the state they had, as after a restart of the app. Nothing when nothing plays.
    static void refresh(Context c) {
        if (session == null || metaKey.isEmpty()) return;
        if (!madeWithoutNotifications) {
            notify(c);
            return;
        }
        final MediaMetadata meta = session.getController().getMetadata();
        final PlaybackState state = session.getController().getPlaybackState();
        final String key = metaKey;
        release(c);
        metaKey = key;
        ensure(c);
        if (meta != null) session.setMetadata(meta);
        if (state != null) session.setPlaybackState(state);
        session.setActive(true);
        notify(c);
    }

    private static boolean allowed(Context c) {
        return c.getSystemService(NotificationManager.class).areNotificationsEnabled();
    }

    // The session and its notification go; the track, the cover and audio focus stay (ensure + update bring them back).
    private static void release(Context c) {
        PlaybackService.leaveForeground();   // the service itself stays: notify() brings it back to the foreground
        c.getSystemService(NotificationManager.class).cancel(NOTIFICATION_ID);
        if (session != null) {
            session.setActive(false);
            session.release();
            session = null;
        }
        metaKey = "";   // update() sets the metadata again
        madeWithoutNotifications = false;
    }

    static void clear(Context c) {
        metaKey = "";
        playing = false;
        resumeOnGain = false;
        if (hasFocus) audio.abandonAudioFocusRequest(focusRequest);
        hasFocus = false;
        if (session != null) session.setActive(false);
        PlaybackService.stop(c);
        c.getSystemService(NotificationManager.class).cancel(NOTIFICATION_ID);
    }

    private static boolean requestFocus() {
        hasFocus = audio.requestAudioFocus(focusRequest) == AudioManager.AUDIOFOCUS_REQUEST_GRANTED;
        return hasFocus;
    }

    private static void focusChanged(int change) {
        switch (change) {
            case AudioManager.AUDIOFOCUS_GAIN:
                hasFocus = true;
                if (resumeOnGain && !playing) MainActivity.nativeMediaButton(PLAY);
                resumeOnGain = false;
                break;
            case AudioManager.AUDIOFOCUS_LOSS:   // another player took over: stay paused
                hasFocus = false;
                resumeOnGain = false;
                if (playing) MainActivity.nativeMediaButton(PAUSE);
                break;
            case AudioManager.AUDIOFOCUS_LOSS_TRANSIENT:   // a call, a voice prompt: pause until it is over
                resumeOnGain = playing;
                if (playing) MainActivity.nativeMediaButton(PAUSE);
                break;
            default:   // LOSS_TRANSIENT_CAN_DUCK: Android lowers the volume itself (setWillPauseWhenDucked(false))
                break;
        }
    }

    private static void ensure(Context c) {
        if (session != null) return;
        if (audio == null) {   // kept when the session is made again (release): the focus held stays this request's
            audio = c.getSystemService(AudioManager.class);
            focusRequest = new AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
                    .setAudioAttributes(MEDIA)
                    .setWillPauseWhenDucked(false)
                    .setOnAudioFocusChangeListener(Media::focusChanged, main)
                    .build();
        }
        NotificationChannel ch = new NotificationChannel(CHANNEL, "Playback", NotificationManager.IMPORTANCE_LOW);
        ch.setShowBadge(false);
        c.getSystemService(NotificationManager.class).createNotificationChannel(ch);
        session = new MediaSession(c, "ShadeTube");
        madeWithoutNotifications = !allowed(c);
        session.setPlaybackToLocal(MEDIA);   // the music stream: the volume keys and the system's player know it
        session.setCallback(new MediaSession.Callback() {
            @Override public void onPlay() { MainActivity.nativeMediaButton(PLAY); }
            @Override public void onPause() { MainActivity.nativeMediaButton(PAUSE); }
            @Override public void onSkipToNext() { MainActivity.nativeMediaButton(NEXT); }
            @Override public void onSkipToPrevious() { MainActivity.nativeMediaButton(PREVIOUS); }
            @Override public void onStop() { MainActivity.nativeMediaButton(STOP); }
            @Override public void onSeekTo(long pos) { MainActivity.nativeMediaSeek(pos); }
        });
        // A tap on the notification brings the app back.
        Intent open = new Intent(c, MainActivity.class).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP);
        session.setSessionActivity(PendingIntent.getActivity(c, 0, open, PendingIntent.FLAG_IMMUTABLE));
    }

    // The whole metadata from the current fields. The picture goes in as ALBUM_ART and ART: some OEM players (islands,
    // music cards) read only one of them.
    private static void setMetadata() {
        MediaMetadata.Builder b = new MediaMetadata.Builder()
                .putString(MediaMetadata.METADATA_KEY_TITLE, title)
                .putString(MediaMetadata.METADATA_KEY_ARTIST, artist)
                .putString(MediaMetadata.METADATA_KEY_ALBUM, album)
                .putLong(MediaMetadata.METADATA_KEY_DURATION, duration);
        if (cover != null) {
            b.putBitmap(MediaMetadata.METADATA_KEY_ALBUM_ART, cover);
            b.putBitmap(MediaMetadata.METADATA_KEY_ART, cover);
        }
        session.setMetadata(b.build());
    }

    // The cover decoded off the main thread, scaled down to about 512 px (the system's players draw it small). When it is
    // ready and still the file of the track on screen (not one skipped past meanwhile), the metadata and the
    // notification are set again with it: the island, the lock screen and the shade pick it up from either.
    private static void loadCover(Context c, String path) {
        new Thread(() -> {
            Bitmap bmp = null;
            try {
                BitmapFactory.Options o = new BitmapFactory.Options();
                o.inJustDecodeBounds = true;
                BitmapFactory.decodeFile(path, o);
                int sample = 1;
                while (Math.max(o.outWidth, o.outHeight) / (sample * 2) >= 512) sample *= 2;
                o = new BitmapFactory.Options();
                o.inSampleSize = sample;
                bmp = BitmapFactory.decodeFile(path, o);
            } catch (Exception ignored) {
            }
            final Bitmap got = bmp;
            main.post(() -> {
                if (got == null || !path.equals(coverFile) || session == null || metaKey.isEmpty()) return;
                cover = got;
                setMetadata();
                notify(c);
            });
        }, "cover").start();
    }

    private static Notification.Action action(Context c, int icon, String name, int button) {
        Intent i = new Intent(c, MediaActionReceiver.class).putExtra("button", button);
        PendingIntent pi = PendingIntent.getBroadcast(c, button, i, PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
        return new Notification.Action.Builder(Icon.createWithResource(c, icon), name, pi).build();
    }

    @SuppressWarnings("deprecation")
    private static void notify(Context c) {
        Notification.Builder b = new Notification.Builder(c, CHANNEL)
                .setSmallIcon(android.R.drawable.ic_media_play)
                .setContentTitle(title)
                .setContentText(artist)
                .setLargeIcon(cover)
                .setContentIntent(session.getController().getSessionActivity())
                .setOngoing(playing)
                .setVisibility(Notification.VISIBILITY_PUBLIC)
                .setCategory(Notification.CATEGORY_TRANSPORT)   // media playback controls
                .setShowWhen(false)
                .setDeleteIntent(PendingIntent.getBroadcast(c, DISMISSED,   // swiped away while paused
                        new Intent(c, MediaActionReceiver.class).putExtra("button", DISMISSED),
                        PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT));
        // Android 10-12 show these; 13+ builds its controls from the session's actions.
        b.addAction(action(c, android.R.drawable.ic_media_previous, "Previous", PREVIOUS));
        b.addAction(playing ? action(c, android.R.drawable.ic_media_pause, "Pause", PAUSE)
                            : action(c, android.R.drawable.ic_media_play, "Play", PLAY));
        b.addAction(action(c, android.R.drawable.ic_media_next, "Next", NEXT));
        b.setStyle(new Notification.MediaStyle().setMediaSession(session.getSessionToken()).setShowActionsInCompactView(0, 1, 2));
        current = b.build();
        // Paused by a call or a voice prompt, it plays on by itself afterwards: the service stays in the foreground, else
        // Android may not let a background app start its audio again (Android 12+ foreground rules, Android 17's
        // background audio rules). Paused by the user, it leaves the foreground and the notification can be swiped.
        if (playing || resumeOnGain) PlaybackService.start(c);
        else PlaybackService.background(c);
        c.getSystemService(NotificationManager.class).notify(NOTIFICATION_ID, current);
    }
}
