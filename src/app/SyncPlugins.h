#pragma once
// The sync plugins in the app (docs/DEVELOPMENT.md 3.99): the installed plugins (plugins::Store), the runner that hands
// the library sync outbox's events (app/LibrarySync) to them, and what Ayarlar › Bağlantılar › Senkronizasyon eklentileri shows
// (app/SyncPluginsUi.cpp).
//
// Each plugin has one worker thread with its plugins::Runtime (the script's calls wait there, never on the UI thread):
// init() once per load of the module, then getStatus / login / logout / syncBatch as asked. The outbox stays on the UI
// thread: a batch is taken there (at most Options::maxBatch = 25 events), its JSON goes to the worker, and the answer
// comes back to applyResult / failBatch.
//
// When a plugin's events go out:
//   - after the library records something: 4 s after the last record (a few likes in a row are one batch), at most
//     15 s after the first;
//   - at its next retry's time (the outbox's nextDueMs), and right away again while more events are due;
//   - at the start (a few seconds in) and when the network comes back: scheduled retries due at once;
//   - "Şimdi senkronize et" (the same, now).
// A plugin is skipped while it is off, while a required setting has no value, and while a call of it runs.
//
// UI thread, except networkChanged().
#include "core/Async.h"
#include "plugins/Host.h"
#include "plugins/Store.h"
#include "app/LibraryPull.h"
#include "app/SyncOutbox.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace st::app::syncplugins {

struct Status {
    bool known = false;          // getStatus() answered since the module loaded
    bool authenticated = false;
    std::string accountLabel;
    std::string message;
};

// "Kitaplığı al" (capability "library.pull"): the plugin's library brought in page by page (app/LibraryPull).
struct Pull {
    bool running = false;
    int pages = 0;
    libpull::Progress progress;   // the last page's
};
struct PullSummary {
    libpull::Totals totals;
    bool finished = false;        // every page came
    bool cancelled = false;
    std::string error;
};

struct Info {
    plugins::Installed installed;
    Status status;
    libsync::Counts counts;
    std::string lastError;        // the outbox's (the last failed batch / event), else the last failed call's
    int64_t lastSuccessMs = 0;
    std::vector<std::string> missingSettings;
    std::string busy;             // "" | "sync" | "login" | "logout" | "status" | "remove" | "pull"
    bool canPull = false;         // the manifest has "library.pull"
    Pull pull;
    std::optional<PullSummary> lastPull;   // this run's last one
};

void init();   // after initLibrarySync()

std::vector<Info> list();
std::optional<Info> get(const std::string& id);
plugins::Store& store();

// A folder or a .zip (Store::install, off the UI thread). done(id, "") or done("", the reason). An update (same id)
// keeps the plugin's state and restarts its script.
void install(const std::filesystem::path& source, std::function<void(std::string id, std::string error)> done);
// Its script stops, its browser profile (cookies, site data) is cleared, its folder and its place in the outbox go.
void remove(const std::string& id);
void setEnabled(const std::string& id, bool enabled);
// Settings page: the values (Store::setSettings; throws plugins::StorageError). The script reloads on its next call.
void saveSettings(const std::string& id, const nlohmann::json& values);

void syncNow(const std::string& id);
// pullLibrary({cursor}) page by page (at most libpull::kMaxPages; each page's call has 120 s), every page matched in
// the active catalog and written with the library's sync paused, the ids kept in the outbox's mappings. Only for a
// plugin with "library.pull" that is on, has its settings and is signed in; a toast gives the totals at the end.
void pullLibrary(const std::string& id);
void cancelPull(const std::string& id);
void login(const std::string& id);
void logout(const std::string& id);
void refreshStatus(const std::string& id);
size_t retryFailed(const std::string& id);
std::vector<plugins::LogEntry> logs(const std::string& id);
void clearLogs(const std::string& id);

// Something about the plugins changed (a call ended, a batch went out, the list): UI thread.
void subscribe(Lifetime::Ref ref, std::function<void()> fn);

// The network changed (any thread; app/NetworkWatch).
void networkChanged();

} // namespace st::app::syncplugins
