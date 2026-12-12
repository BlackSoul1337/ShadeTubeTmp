// Smtc on Android (see Smtc.h): the activity's MediaSession (MainActivity.java, mediaUpdate / mediaClear): the media
// notification, the lock screen, Bluetooth / headset buttons and Android's media controls. While something plays, the
// activity keeps PlaybackService in the foreground so the system lets the app play on in the background.
//
// Buttons arrive on Android's main thread (MainActivity: nativeMediaButton / nativeMediaSeek) and are posted to the UI
// thread, where they reach the one live Smtc (none after its destruction). The cover: fetched through the app's own HTTP
// stack (its proxy, like MPRIS on Linux) into <cache>/media, and the activity gets the local file ("" while it loads).
// A cover that arrives with the track a moment later (the album's images filled in) counts as a change and is pushed.
// Volume, shuffle and repeat have no notification controls here.
#include "app/Smtc.h"
#include "app/AppContext.h"
#include "core/I18n.h"
#include "ui/Popups.h"

#include "core/Android.h"
#include "core/Async.h"
#include "core/Dispatcher.h"
#include "core/Http.h"
#include "core/Log.h"
#include "core/Paths.h"

#include <glib.h>
#include <jni.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <vector>

namespace st::app {

namespace {

Smtc* g_live = nullptr;   // UI thread

std::string coverUrl(const catalog::Track& t) {
    const auto* img = catalog::pickImage(t.album.images, 480);
    if (!img) return {};
    const std::string& u = img->url;
    if (u.rfind("https://", 0) == 0 || u.rfind("http://", 0) == 0 || u.rfind("file://", 0) == 0) return u;
    return {};
}

// The local library's cover (a file:// URL): its path when the file is there, else "".
std::string localCoverPath(const std::string& cover) {
    if (cover.rfind("file://", 0) != 0) return {};
    gchar* path = g_filename_from_uri(cover.c_str(), nullptr, nullptr);
    if (!path) return {};
    std::string out;
    if (g_file_test(path, G_FILE_TEST_IS_REGULAR)) out = path;
    g_free(path);
    return out;
}

// FNV-1a: a stable, path-safe file name for a cover URL.
std::string hashHex(std::string_view s) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return std::format("{:016x}", h);
}

std::string joinArtists(const catalog::Track& t) {
    std::string out;
    for (const auto& a : t.artists) {
        if (a.name.empty()) continue;
        if (!out.empty()) out += ", ";
        out += a.name;
    }
    return out;
}

} // namespace

struct Smtc::Impl {
    bool ready = false;
    Lifetime life;          // cover downloads
    std::string trackKey, title, artist, album;
    std::string coverFor;   // the cover URL of the track on screen
    std::string loading;    // the cover URL being downloaded (one download per URL; a retag doesn't start another)
    std::string cover;      // its local file, handed to the activity ("" while it loads / none)
    bool playing = false, canPrev = true, canNext = true;
    int64_t position = 0, duration = 0;

    // The session's whole state at once (the activity rebuilds its metadata only when the track changed).
    void push() {
        if (!ready) return;
        JNIEnv* env = android::env();
        jobject act = android::activity();
        if (!env || !act) return;
        jclass cls = env->GetObjectClass(act);
        jmethodID m = env->GetMethodID(cls, "mediaUpdate",
                                       "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;ZJJZZ)V");
        if (m) {
            jstring jt = android::newString(env, title), ja = android::newString(env, artist),
                    jal = android::newString(env, album), jc = android::newString(env, cover);
            env->CallVoidMethod(act, m, jt, ja, jal, jc, static_cast<jboolean>(playing), static_cast<jlong>(position),
                                static_cast<jlong>(duration), static_cast<jboolean>(canPrev), static_cast<jboolean>(canNext));
            for (jstring s : {jt, ja, jal, jc}) env->DeleteLocalRef(s);
        }
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
    }
};

Smtc::Smtc() : impl_(std::make_unique<Impl>()) {}

Smtc::~Smtc() {
    if (g_live == this) g_live = nullptr;
    if (impl_->ready) android::callVoid("mediaClear", "()V");
}

bool Smtc::init(void*) {
    if (impl_->ready) return true;
    impl_->ready = android::activity() != nullptr;
    if (impl_->ready) g_live = this;
    ST_LOG_INFO("smtc", "media session {}", impl_->ready ? "ready" : "unavailable (no activity)");
    return impl_->ready;
}

bool Smtc::ready() const { return impl_->ready; }

void Smtc::setTrack(const catalog::Track& t) {
    auto& i = *impl_;
    const std::string url = coverUrl(t);
    const std::string artist = joinArtists(t);
    const std::string id = t.id + '\x1f' + t.name;
    const std::string key = id + '\x1f' + artist + '\x1f' + t.album.name + '\x1f' + url;
    if (key == i.trackKey) return;
    const bool newTrack = i.trackKey.rfind(id + '\x1f', 0) != 0;
    i.trackKey = key;
    i.title = t.name;
    i.artist = artist;
    i.album = t.album.name;
    if (newTrack) {
        i.position = 0;
        i.duration = t.durationMs;
    }
    // The cover to <cache>/media/<hash>.img, reused while it is there; the newest few files stay. A cached one goes
    // out with the track's first push (the island and the shade don't flash an empty cover in between).
    const std::filesystem::path dir = paths::cacheDir() / "media";
    const std::filesystem::path file = dir / (hashHex(url) + ".img");
    if (url != i.coverFor) {
        i.coverFor = url;
        i.cover = localCoverPath(url);
        std::error_code ec;
        if (i.cover.empty() && !url.empty() && url.rfind("file://", 0) != 0 && std::filesystem::exists(file, ec) &&
            std::filesystem::file_size(file, ec) > 0) {
            i.cover = file.string();
            // Newest again: the clean-up after a download keeps the newest files, and this one is on screen.
            std::filesystem::last_write_time(file, std::filesystem::file_time_type::clock::now(), ec);
        }
    }
    i.push();
    if (url.empty() || !i.cover.empty() || url.rfind("file://", 0) == 0 || i.loading == url) return;
    i.loading = url;
    static std::atomic<unsigned> tmpSeq{0};
    const unsigned seq = ++tmpSeq;
    async(
        Priority::Low, i.life.ref(),
        [url, dir, file, seq] {
            http::Limits limits;
            limits.maxBytes = 4 * 1024 * 1024;
            limits.timeout = std::chrono::seconds(20);
            limits.accept = [](std::string_view type) { return type.starts_with("image/"); };
            auto r = http::getLimited(url, limits);
            if (r.statusCode < 200 || r.statusCode >= 300 || r.body.empty()) throw std::runtime_error(std::format("HTTP {}", r.statusCode));
            std::error_code ec2;
            std::filesystem::create_directories(dir, ec2);
            std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> old;
            for (const auto& e : std::filesystem::directory_iterator(dir, ec2))
                if (e.is_regular_file(ec2) && e.path().extension() != ".tmp")   // another download's file in the making
                    old.emplace_back(e.last_write_time(ec2), e.path());
            std::sort(old.begin(), old.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            for (size_t k = 3; k < old.size(); ++k) std::filesystem::remove(old[k].second, ec2);
            const std::filesystem::path tmp = file.string() + '.' + std::to_string(seq) + ".tmp";   // its own
            {
                std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                out.write(r.body.data(), static_cast<std::streamsize>(r.body.size()));
                if (!out) throw std::runtime_error("cover not written");
            }
            std::filesystem::rename(tmp, file);
            return file;
        },
        [this, url](Result<std::filesystem::path> r) {
            if (impl_->loading == url) impl_->loading.clear();
            if (!r) {
                ST_LOG_WARN("smtc", "cover not loaded: {}", r.errorMessage());
                return;
            }
            if (impl_->coverFor != url) return;   // another track by now
            impl_->cover = r->string();
            impl_->push();
        });
}

void Smtc::setPlaying(bool playing) {
    if (playing == impl_->playing) return;
    impl_->playing = playing;
    impl_->push();
}

void Smtc::setTimeline(int64_t positionMs, int64_t durationMs) {
    auto& i = *impl_;
    // The session extrapolates the position while playing: only a seek (a jump) or a new length is sent.
    const int64_t expected = i.position + (i.playing ? 1000 : 0);
    const bool jumped = std::llabs(positionMs - expected) > 2500;
    i.position = positionMs;
    if (!jumped && durationMs == i.duration) return;
    i.duration = durationMs;
    i.push();
}

void Smtc::setNavigation(bool canPrevious, bool canNext) {
    if (canPrevious == impl_->canPrev && canNext == impl_->canNext) return;
    impl_->canPrev = canPrevious;
    impl_->canNext = canNext;
    impl_->push();
}

void Smtc::clear() {
    auto& i = *impl_;
    i.trackKey.clear();
    i.playing = false;
    if (i.ready) android::callVoid("mediaClear", "()V");
}

void Smtc::setVolume(double) {}   // the system's own volume keys
void Smtc::setShuffle(bool) {}
void Smtc::setLoop(Loop) {}

} // namespace st::app

// ---- from MainActivity's MediaSession callback (Android's main thread) -----------------------------------------------

extern "C" JNIEXPORT void JNICALL Java_io_github_shadesofdeath_shadetube_MainActivity_nativeMediaButton(JNIEnv*, jobject,
                                                                                                        jint button) {
    st::Dispatcher::post([button] {
        auto* s = st::app::g_live;
        if (!s || !s->onButton) return;
        using B = st::app::Smtc::Button;
        static constexpr B kButtons[] = {B::Play, B::Pause, B::Next, B::Previous, B::Stop};
        if (button >= 0 && button < 5) s->onButton(kButtons[button]);
    });
}

extern "C" JNIEXPORT void JNICALL Java_io_github_shadesofdeath_shadetube_MainActivity_nativeMediaSeek(JNIEnv*, jobject,
                                                                                                      jlong positionMs) {
    st::Dispatcher::post([positionMs] {
        if (auto* s = st::app::g_live; s && s->onSeek) s->onSeek(static_cast<int64_t>(positionMs));
    });
}

// Music plays while Android doesn't let the app post notifications: no player in the shade, on the lock screen or in an
// OEM's music card (Origin Island). Said once a run, with the way to the app's notification settings.
extern "C" JNIEXPORT void JNICALL Java_io_github_shadesofdeath_shadetube_MainActivity_nativeNotificationsOff(JNIEnv*, jclass) {
    st::Dispatcher::post([] {
        auto* w = st::app::ctx().window;
        if (!w) return;
        st::ui::Toasts::show(w, st::tr(L"Bildirimler kapalı: oynatıcı kilit ekranında ve bildirimlerde görünmüyor."),
                             st::ui::ToastKind::Info, st::tr(L"Ayarları aç"),
                             [] { st::android::callVoid("openNotificationSettings", "()V"); });
    });
}
