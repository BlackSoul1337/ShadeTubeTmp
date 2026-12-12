#pragma once
// Android: what the activity's events do to the app's windows (Window_android.cpp). app/main_android.cpp receives them
// from Java on Android's main thread and posts them here: every function runs on the UI thread.
//
// One surface: the activity's SurfaceView shows the first window that is shown (the main window). Other windows (the
// mini player, the video window) never get a surface; they are laid out and painted only for renderToPng.
#ifdef __ANDROID__
#include <android/native_window.h>

#include <string_view>

namespace st::ui::androidwin {

// The SurfaceView's surface (a reference of ours, released when it goes) at its size in pixels; null: it went.
void setSurface(ANativeWindow* surface, int widthPx, int heightPx);
// The activity is in the foreground (resumed) or not (stopped: no frames, the soft keyboard state forgotten).
void setForeground(bool on);

// MotionEvent: ACTION_DOWN 0, UP 1, MOVE 2, CANCEL 3 for the first pointer (others are ignored), in surface pixels.
void touch(int action, float xPx, float yPx, double eventMs = 0);   // eventMs: when the screen sampled it (uptime)
// A KeyEvent of a hardware keyboard or the soft keyboard's named keys: its key code, the character it types (0: none),
// its meta state, pressed or released.
void key(int keyCode, int unicodeChar, int metaState, bool down);
// Text the input method committed (typed, a suggestion, a paste through the keyboard).
void commitText(std::string_view utf8);
// The input method deleted `before` characters before the caret (its backspace).
void deleteBefore(int before);
// The system back gesture / button: closes the topmost overlay (Esc), else goes back a page.
void back();
// The soft keyboard came up or went away (as the window's insets show it), covering the surface's bottom `coverPx`
// pixels (0: down). The surface keeps its size; the window lays out above the keyboard. Put away by the user (Back,
// the launcher) while a text field wanted it: the field lets go of the focus, so it doesn't pop up again by itself.
void imeVisible(bool on, int coverPx);
// The soft keyboard is up: the phone layout hides its bottom bars above it.
bool imeShown();

// A display refresh (Choreographer's frame time, ms on the uptime clock): any thread. Frames are timed on the grid these
// marks set (Window::frameTime), so an animation moves the same distance every refresh. Returns whether the activity
// should keep sending them (something animated lately).
bool vsync(double ms);

} // namespace st::ui::androidwin
#endif
