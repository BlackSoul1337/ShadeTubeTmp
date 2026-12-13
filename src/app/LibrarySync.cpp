#include "app/LibrarySync.h"

#include "app/AppContext.h"
#include "player/Player.h"
#include "core/Async.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/SafeFile.h"

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace st::app {

namespace {

constexpr const char* kTag = "libsync";
constexpr int64_t kCompactEveryMs = 60 * 1000;

struct State {
    std::unique_ptr<libsync::Outbox> outbox;
    std::filesystem::path file;
    bool dirty = false;
    int64_t lastCompactMs = 0;
    std::vector<std::function<void()>> recorded;
};

State& g() {
    static State s;
    return s;
}

// A copy (payloads are shared) is serialized on a worker: building the JSON of a big import never runs on the UI thread.
void save(bool now) {
    auto& s = g();
    if (!s.outbox) return;
    s.dirty = false;
    auto copy = std::make_shared<libsync::Outbox>(*s.outbox);
    const uint64_t ticket = safefile::ticket();
    auto write = [file = s.file, copy, ticket] {
        const std::string text = copy->toJson().dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        if (!safefile::write(file, text, {.ticket = ticket})) ST_LOG_WARN(kTag, "could not save sync-outbox.json");
    };
    if (now) write();
    else background(Priority::Low, std::move(write));
}

} // namespace

namespace libsync {

Outbox* outbox() { return g().outbox.get(); }

int64_t nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

void markDirty() { g().dirty = true; }

void onRecorded(std::function<void()> fn) { g().recorded.push_back(std::move(fn)); }

} // namespace libsync

void initLibrarySync() {
    auto& s = g();
    s.outbox = std::make_unique<libsync::Outbox>();
    s.file = paths::appData() / L"sync-outbox.json";
    // A damaged file goes aside as sync-outbox.json.corrupt and the previous save is loaded (core/SafeFile).
    if (!s.outbox->load(s.file) && std::filesystem::exists(s.file))
        ST_LOG_WARN(kTag, "sync-outbox.json has nothing usable; starting empty");
    s.outbox->compact(libsync::nowMs());

    Library& lib = ctx().library;
    lib.syncWanted = [] { return g().outbox && g().outbox->wanted(); };
    lib.syncRecord = [](std::vector<libsync::Record> records) {
        auto& st = g();
        if (!st.outbox) return;
        st.outbox->append(std::move(records), libsync::nowMs());
        st.dirty = true;
        for (const auto& fn : st.recorded) fn();
    };

    lib.knownTrack = [](const std::string& id) -> const catalog::Track* {
        const catalog::Track* t = ctx().player ? ctx().player->current() : nullptr;
        return t && t->id == id ? t : nullptr;
    };

    ctx().housekeepingHooks.push_back([] {
        auto& st = g();
        if (!st.outbox) return;
        const int64_t now = libsync::nowMs();
        if (now - st.lastCompactMs >= kCompactEveryMs) {
            st.lastCompactMs = now;
            const size_t before = st.outbox->size();
            st.outbox->compact(now);
            if (st.outbox->size() != before) st.dirty = true;
        }
        if (st.dirty) save(false);
    });
    ctx().persistHooks.push_back([] {
        if (g().dirty) save(true);
    });
    ST_LOG_INFO(kTag, "{} event(s), {} plugin(s)", s.outbox->size(), s.outbox->plugins().size());
}

} // namespace st::app
