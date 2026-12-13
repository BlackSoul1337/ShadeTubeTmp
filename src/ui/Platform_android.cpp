// Android's halves of the clipboard, the native menu and the file dialogs (ui/Clipboard.h, ui/NativeMenu.h,
// ui/FileDialog.h). The desktop settings the widgets follow (ui::sys) are in Window_android.cpp.
#include "core/Android.h"
#include "core/Dispatcher.h"
#include "core/Log.h"
#include "core/Utf.h"
#include "ui/Clipboard.h"
#include "ui/FileDialog.h"
#include "ui/NativeMenu.h"
#include "ui/Popups.h"

#include <glib.h>

namespace st::ui {

namespace clipboard {

void setText(Window*, const std::wstring& text) {
    JNIEnv* e = android::env();
    if (!e) return;
    jstring s = android::newString(e, toUtf8(text));
    android::callVoid("setClipboard", "(Ljava/lang/String;)V", s);
    e->DeleteLocalRef(s);
}

void readText(Window*, std::function<void(std::wstring text)> done) {
    if (done) done(toWide(android::callString("getClipboard", "()Ljava/lang/String;")));
}

bool setImage(const uint8_t*, int, int, int) { return false; }

} // namespace clipboard

// The app's own menu (ui/Popups) at the anchor: Android has no native popup menu for a drawn surface.
namespace nativemenu {

void popup(Window* window, gfx::Point anchor, const std::vector<Item>& items, std::function<void(int id)> chosen) {
    std::vector<MenuItem> menu;
    for (const Item& it : items) {
        if (it.id == 0) {
            menu.push_back(MenuItem::sep());
            continue;
        }
        MenuItem m;
        m.label = it.label;
        m.checked = it.checked;
        m.action = [chosen, id = it.id] {
            if (chosen) chosen(id);
        };
        menu.push_back(std::move(m));
    }
    Menu::open(window, anchor, std::move(menu));
}

} // namespace nativemenu

// Opening goes through the Storage Access Framework: MainActivity.pickFiles shows the system's document picker and
// copies what was picked into the cache, then nativeFilesPicked hands the copies' paths back. Waited for in a nested
// GMainLoop, as FileDialog_gtk.cpp does, so the frame pump and the Dispatcher keep running meanwhile. Saving and
// picking a folder are not wired up yet (CREATE_DOCUMENT / OPEN_DOCUMENT_TREE give no file system path): those are
// "cancelled".
namespace filedialog {

namespace {

struct PickWait {
    GMainLoop* loop = nullptr;
    std::vector<std::filesystem::path> paths;
};
PickWait* g_pick = nullptr;   // UI thread: the open() waiting now

} // namespace

std::filesystem::path save(Window*, const Options& o) {
    ST_LOG_INFO("ui", "file dialog \"{}\": saving is not available on Android yet", toUtf8(o.title));
    return {};
}

std::vector<std::filesystem::path> open(Window*, const Options& o, bool multiple) {
    if (g_pick || !android::activity()) return {};   // one picker at a time
    PickWait wait;
    wait.loop = g_main_loop_new(nullptr, FALSE);
    g_pick = &wait;
    ST_LOG_INFO("ui", "file dialog \"{}\": document picker", toUtf8(o.title));
    android::callVoid("pickFiles", "(Z)V", static_cast<jboolean>(multiple ? JNI_TRUE : JNI_FALSE));
    g_main_loop_run(wait.loop);
    g_pick = nullptr;
    g_main_loop_unref(wait.loop);
    if (!multiple && wait.paths.size() > 1) wait.paths.resize(1);
    return std::move(wait.paths);
}

std::filesystem::path folder(Window*, const Options& o) {
    ST_LOG_INFO("ui", "folder dialog \"{}\": not available on Android yet", toUtf8(o.title));
    return {};
}

} // namespace filedialog

} // namespace st::ui

// MainActivity.onActivityResult (from its copying thread): the picked documents' copies, none when cancelled.
extern "C" JNIEXPORT void JNICALL Java_io_github_shadesofdeath_shadetube_MainActivity_nativeFilesPicked(JNIEnv* env, jclass,
                                                                                                        jobjectArray paths) {
    std::vector<std::filesystem::path> got;
    const jsize n = paths ? env->GetArrayLength(paths) : 0;
    for (jsize i = 0; i < n; ++i) {
        auto* s = static_cast<jstring>(env->GetObjectArrayElement(paths, i));
        if (!s) continue;
        got.emplace_back(st::android::toUtf8(env, s));
        env->DeleteLocalRef(s);
    }
    st::Dispatcher::post([got = std::move(got)]() mutable {
        auto* w = st::ui::filedialog::g_pick;
        if (!w) return;
        w->paths = std::move(got);
        g_main_loop_quit(w->loop);
    });
}
