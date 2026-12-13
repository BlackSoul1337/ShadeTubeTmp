#include "app/SyncPlugins.h"

#include "app/AppContext.h"
#include "app/CatalogMatch.h"
#include "app/LibrarySync.h"
#include "app/Source.h"
#include "core/I18n.h"
#include "core/Utf.h"
#include "core/Async.h"
#include "core/Dispatcher.h"
#include "core/Log.h"
#include "plugins/Runtime.h"
#include "plugins/WebView.h"

#include <YoutubeExplode/Common/Cancellation.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <format>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace st::app::syncplugins {

namespace {

using nlohmann::json;
using plugins::PluginError;

constexpr const char* kTag = "syncplugins";
constexpr int64_t kDebounceMs = 4000;       // after the library's last record
constexpr int64_t kDebounceMaxMs = 15000;   // ... at most this long after its first
constexpr int64_t kStartDelayMs = 5000;     // the start's own work first
constexpr int64_t kNetworkDelayMs = 3000;   // a network change: let it settle
constexpr int64_t kMaxTimerMs = 6 * 3600 * 1000;

// One plugin's script thread: its jobs run in order, each with the plugin's Runtime (loaded on first use, again after
// a timeout / cancel / reload). init() runs before the first other call of each load.
class Worker {
public:
    Worker(std::string id, std::shared_ptr<plugins::LogBuffer> logs) : id_(std::move(id)), logs_(std::move(logs)) {
        thread_ = std::thread([this] { run(); });
    }
    ~Worker() {
        {
            std::lock_guard lock(m_);
            stop_ = true;
            jobs_.clear();
        }
        cancel();
        cv_.notify_all();
        thread_.join();
    }
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;

    void post(std::function<void(Worker&)> job) {
        {
            std::lock_guard lock(m_);
            if (stop_) return;
            jobs_.push_back(std::move(job));
        }
        cv_.notify_all();
    }
    // Stops the running call (any thread).
    void cancel() {
        std::lock_guard lock(m_);
        if (rt_) rt_->cancel();
    }
    // The next call loads the script afresh (an update, new settings).
    void reload() { reload_ = true; }

    // Worker thread.
    json call(std::string_view method, const json& args = json::array()) {
        std::shared_ptr<plugins::Runtime> rt = runtime();
        try {
            if (!inited_ && method != "init") {
                if (rt->has("init")) rt->call("init");
                inited_ = true;
            }
            return rt->call(method, args);
        } catch (const PluginError& e) {
            // After a timeout or a cancel the module is loaded afresh: its init() runs again.
            if (e.kind == PluginError::Kind::Timeout || e.kind == PluginError::Kind::Cancelled || e.kind == PluginError::Kind::Load)
                inited_ = false;
            throw;
        }
    }
    bool has(std::string_view method) { return runtime()->has(method); }
    // The plugin's browser profile (cookies, site storage, its Android profile): after a sign-out, so the next sign-in
    // starts at an empty form. Nothing to do for a plugin without "webview".
    void clearWebView() {
        const auto installed = store().get(id_);
        if (!installed || !installed->manifest.webview || !plugins::webViewBackend()) return;
        runtime()->host().webviewClear(YoutubeExplode::CancellationToken{});
    }

private:
    std::shared_ptr<plugins::Runtime> runtime() {
        std::shared_ptr<plugins::Runtime> rt;
        {
            std::lock_guard lock(m_);
            if (reload_.exchange(false)) rt_.reset();
            rt = rt_;
        }
        if (rt) return rt;
        plugins::Store& s = store();
        const auto installed = s.get(id_);
        if (!installed) throw std::runtime_error("the plugin is not installed");
        std::string source;
        try {
            source = s.entrySource(id_);
        } catch (const std::exception& e) {
            throw std::runtime_error(e.what());
        }
        auto host = std::make_shared<plugins::Host>(s, installed->manifest, logs_);
        rt = std::make_shared<plugins::Runtime>(std::move(host), std::move(source), installed->manifest.entry);
        inited_ = false;
        std::lock_guard lock(m_);
        rt_ = rt;
        return rt;
    }
    void run() {
        for (;;) {
            std::function<void(Worker&)> job;
            {
                std::unique_lock lock(m_);
                cv_.wait(lock, [&] { return stop_ || !jobs_.empty(); });
                if (stop_) return;
                job = std::move(jobs_.front());
                jobs_.pop_front();
            }
            try {
                job(*this);
            } catch (const std::exception& e) {
                ST_LOG_WARN(kTag, "{}: {}", id_, e.what());
            }
        }
    }

    std::string id_;
    std::shared_ptr<plugins::LogBuffer> logs_;
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<std::function<void(Worker&)>> jobs_;
    std::shared_ptr<plugins::Runtime> rt_;
    std::atomic<bool> reload_{false};
    bool inited_ = false;   // worker thread
    bool stop_ = false;
    std::thread thread_;
};

struct PullJob {
    std::atomic<bool> cancelled{false};
    YoutubeExplode::CancellationTokenSource cts;   // the catalog matching
    std::mutex m;
    Pull view;                                       // guarded by m
};

struct Plugin {
    std::string id;
    std::shared_ptr<Worker> worker;
    std::shared_ptr<plugins::LogBuffer> logs = std::make_shared<plugins::LogBuffer>();
    Status status;
    std::string busy;
    std::string callError;   // the last failed call that was not a batch (login, getStatus...)
    bool again = false;      // a sync was asked for while a call ran
    uint64_t timer = 0;
    bool removing = false;
    std::shared_ptr<PullJob> pull;
    std::optional<PullSummary> lastPull;
};

struct State {
    std::unique_ptr<plugins::Store> store;
    std::map<std::string, Plugin> plugins;
    std::vector<std::pair<Lifetime::Ref, std::function<void()>>> subscribers;
    int64_t firstRecordMs = 0;
    uint64_t debounceTimer = 0, networkTimer = 0;
    bool shuttingDown = false;
};

// Never destroyed: worker threads may still be ending when the process exits.
State& g() {
    static State* s = new State;
    return *s;
}

Plugin* find(const std::string& id) {
    auto it = g().plugins.find(id);
    return it == g().plugins.end() || it->second.removing ? nullptr : &it->second;
}

Worker& worker(Plugin& p) {
    if (!p.worker) p.worker = std::make_shared<Worker>(p.id, p.logs);
    return *p.worker;
}

// The worker's thread is joined off the UI thread (a call may take a moment to notice its cancel).
void retire(Plugin& p) {
    if (!p.worker) return;
    p.worker->cancel();
    std::shared_ptr<Worker> w = std::move(p.worker);
    background(Priority::Low, [w]() mutable { w.reset(); });
}

void notify() {
    auto& subs = g().subscribers;
    std::erase_if(subs, [](const auto& s) { return s.first.expired(); });
    const auto copy = subs;
    for (const auto& [ref, fn] : copy)
        if (!ref.expired()) fn();
}

void cancelTimer(Plugin& p) {
    if (p.timer) Dispatcher::cancelDelayed(p.timer);
    p.timer = 0;
}

// Whether its events may go out now (apart from a call running).
bool eligible(const std::string& id) {
    auto* ob = libsync::outbox();
    if (g().shuttingDown || !ob || !ob->hasPlugin(id) || !ob->active(id)) return false;
    const auto inst = store().get(id);
    return inst && inst->enabled && store().missingSettings(id).empty();
}

std::string what(std::exception_ptr e) {
    try {
        std::rethrow_exception(e);
    } catch (const std::exception& x) {
        return x.what();
    } catch (...) {
        return "unknown error";
    }
}

void kick(const std::string& id);

// A timer at the plugin's next retry.
void schedule(Plugin& p) {
    cancelTimer(p);
    auto* ob = libsync::outbox();
    if (!ob || !p.busy.empty() || !eligible(p.id)) return;
    const int64_t now = libsync::nowMs();
    const auto due = ob->nextDueMs(p.id, now);
    if (!due) return;
    const int64_t delay = std::clamp<int64_t>(*due - now, 0, kMaxTimerMs);
    p.timer = Dispatcher::postDelayed(std::chrono::milliseconds(delay), [id = p.id] {
        if (auto* q = find(id)) {
            q->timer = 0;
            kick(id);
        }
    });
}

void batchDone(const std::string& id, std::optional<json> answer, std::string error) {
    auto* ob = libsync::outbox();
    const int64_t now = libsync::nowMs();
    Plugin* p = find(id);
    if (ob && ob->hasPlugin(id)) {
        std::string why;
        std::optional<libsync::DeliveryResult> result;
        if (answer) {
            result = libsync::DeliveryResult::fromJson(*answer, &why);
            if (!result) error = "syncBatch returned something that is not a SyncResult: " + why;
        }
        if (result) {
            ob->applyResult(id, *result, now);
        } else {
            ob->failBatch(id, error, now);
            if (p) p->logs->add("error", "syncBatch: " + error);
            ST_LOG_WARN(kTag, "{}: the batch failed: {}", id, error);
        }
        libsync::markDirty();
    }
    if (!p) return;
    p->busy.clear();
    notify();
    if (!ob || !eligible(id)) return;
    const auto due = ob->nextDueMs(id, now);
    if (p->again || (due && *due <= now)) {
        p->again = false;
        Dispatcher::post([id] { kick(id); });   // the next batch (posted: the page sees this one's result first)
        return;
    }
    schedule(*p);
}

// The plugin's next batch, when one is due.
void kick(const std::string& id) {
    Plugin* p = find(id);
    auto* ob = libsync::outbox();
    if (!p || !ob || !eligible(id)) return;
    if (!p->busy.empty()) {
        p->again = true;
        return;
    }
    cancelTimer(*p);
    const int64_t now = libsync::nowMs();
    libsync::Batch batch = ob->takeBatch(id, now, ob->options().maxBatch);
    if (batch.empty()) return schedule(*p);
    libsync::markDirty();
    p->busy = "sync";
    notify();
    worker(*p).post([id, batch = std::move(batch)](Worker& w) {
        std::optional<json> answer;
        std::string error;
        try {
            answer = w.call("syncBatch", json::array({libsync::batchJson(batch)}));
        } catch (...) {
            error = what(std::current_exception());
        }
        Dispatcher::post([id, answer = std::move(answer), error = std::move(error)]() mutable {
            batchDone(id, std::move(answer), std::move(error));
        });
    });
}

Status parseStatus(const json& j) {
    Status s;
    s.known = true;
    if (!j.is_object()) {
        s.message = "getStatus() did not return an object";
        return s;
    }
    s.authenticated = j.value("authenticated", false);
    if (const auto a = j.find("accountLabel"); a != j.end() && a->is_string()) s.accountLabel = a->get<std::string>().substr(0, 200);
    if (const auto m = j.find("message"); m != j.end() && m->is_string()) s.message = m->get<std::string>().substr(0, 500);
    return s;
}

// A call that is not a batch: `method` (when the plugin has it), then getStatus().
void runCall(const std::string& id, const std::string& method) {
    Plugin* p = find(id);
    if (!p || !p->busy.empty()) return;
    p->busy = method == "getStatus" ? "status" : method;
    p->callError.clear();
    if (method == "logout") p->status = {};   // not "signed in" while it signs out
    notify();
    worker(*p).post([id, method](Worker& w) {
        std::optional<Status> status;
        std::string error;
        try {
            if (method == "logout") {
                // The script's own sign-out (when it has one), then its browser session, then the status at once:
                // the card turns to "signed out" without a restart.
                std::string scriptError;
                try {
                    if (w.has("logout")) w.call("logout");
                } catch (...) {
                    scriptError = what(std::current_exception());
                }
                try {
                    w.clearWebView();
                } catch (const std::exception& e) {
                    if (scriptError.empty()) scriptError = std::string("clearing its browser session: ") + e.what();
                }
                if (w.has("getStatus")) status = parseStatus(w.call("getStatus"));
                if (!scriptError.empty()) throw std::runtime_error(scriptError);
            } else {
                if (method != "getStatus") {
                    if (!w.has(method)) throw std::runtime_error("the plugin has no " + method + "()");
                    w.call(method);
                }
                if (w.has("getStatus")) status = parseStatus(w.call("getStatus"));
            }
        } catch (...) {
            error = what(std::current_exception());
        }
        Dispatcher::post([id, method, status, error] {
            Plugin* q = find(id);
            if (!q) return;
            q->busy.clear();
            if (status) q->status = *status;
            if (!error.empty()) {
                q->callError = method + ": " + error;
                q->logs->add("error", q->callError);
            }
            notify();
            if (q->again || method == "login") {
                q->again = false;
                kick(id);
            } else {
                schedule(*q);
            }
        });
    });
}

// Scheduled retries due now and a batch, for every plugin that has something waiting.
void wakeAll() {
    auto* ob = libsync::outbox();
    if (!ob) return;
    const int64_t now = libsync::nowMs();
    for (auto& [id, p] : g().plugins) {
        if (p.removing || !eligible(id)) continue;
        const auto c = ob->counts(id);
        if (c.pending == 0 && c.retryScheduled == 0) continue;
        ob->retryNow(id, now);
        kick(id);
    }
}

void recorded() {
    auto& s = g();
    if (s.shuttingDown) return;
    const int64_t now = libsync::nowMs();
    if (s.firstRecordMs == 0) s.firstRecordMs = now;
    const int64_t at = std::min(now + kDebounceMs, s.firstRecordMs + kDebounceMaxMs);
    if (s.debounceTimer) Dispatcher::cancelDelayed(s.debounceTimer);
    s.debounceTimer = Dispatcher::postDelayed(std::chrono::milliseconds(std::max<int64_t>(0, at - now)), [] {
        auto& st = g();
        st.debounceTimer = 0;
        st.firstRecordMs = 0;
        std::vector<std::string> ids;
        for (const auto& [id, p] : st.plugins) ids.push_back(id);
        for (const auto& id : ids) kick(id);
    });
}

// ---- Library pull ----------------------------------------------------------------------------------------------

// app::Library as a pull writes to it.
class LibraryTarget : public libpull::Target {
public:
    const std::vector<catalog::Track>& liked() const override { return lib().liked(); }
    bool isLiked(const std::string& id) const override { return lib().isLiked(id); }
    bool hasPlaylist(const std::string& id) const override { return lib().playlist(id) != nullptr; }
    const std::vector<catalog::Track>* playlistTracks(const std::string& id) const override { return lib().playlistTracks(id); }
    int likeAll(const std::vector<catalog::Track>& tracks) override { return lib().likeAll(tracks); }
    std::string createPlaylist(const std::string& name, const std::string& description) override {
        const std::string id = lib().createPlaylist(name.empty() ? tr(L"Adsız çalma listesi") : toWide(name));
        if (!description.empty()) lib().setPlaylistDescription(id, toWide(description));
        return id;
    }
    int addToPlaylist(const std::string& id, const std::vector<catalog::Track>& tracks) override {
        return lib().addToPlaylist(id, tracks);
    }
    void pauseSync(bool paused) override { lib().pauseSync(paused); }

private:
    static Library& lib() { return ctx().library; }
};

// Runs `fn` on the UI thread and waits for it (a pull's worker: the library is the UI thread's).
template <class T>
T onUi(std::function<T()> fn) {
    auto task = std::make_shared<std::packaged_task<T()>>(std::move(fn));
    auto result = task->get_future();
    Dispatcher::post([task] { (*task)(); });
    return result.get();
}

catmatch::Catalog activeCatalog() {
    return source::active() == source::Catalog::YouTubeMusic ? catmatch::Catalog::YouTubeMusic : catmatch::Catalog::MusicBrainz;
}

void pullDone(const std::string& id, const libpull::Outcome& o) {
    Plugin* p = find(id);
    if (!p) return;
    p->busy.clear();
    p->pull.reset();
    PullSummary sum;
    sum.totals = o.totals;
    sum.finished = o.finished;
    sum.cancelled = o.cancelled;
    sum.error = o.capped ? "stopped after " + std::to_string(libpull::kMaxPages) + " pages" : o.error;
    p->lastPull = sum;
    const std::string line = std::format("pull: {} page(s), {} liked, {} new list(s), {} song(s) into lists, {} skipped{}{}",
                                         o.pages, o.totals.liked, o.totals.playlistsNew, o.totals.playlistSongs,
                                         o.totals.skipped, o.cancelled ? ", cancelled" : "",
                                         sum.error.empty() ? "" : ": " + sum.error);
    p->logs->add(sum.error.empty() ? "info" : "error", line);
    ST_LOG_INFO(kTag, "{}: {}", id, line);
    if (!sum.error.empty()) p->callError = "pullLibrary: " + sum.error;
    const std::wstring totals = i18n::plural(L"{} beğenilen şarkı", o.totals.liked) + L" · " +
                                i18n::plural(L"{} yeni çalma listesi", o.totals.playlistsNew) + L" · " +
                                i18n::plural(L"{} şarkı listelere eklendi", o.totals.playlistSongs);
    if (o.cancelled) toast(i18n::format(tr(L"Kitaplık alımı durduruldu. Eklenenler: {}"), {totals}));
    else if (!sum.error.empty()) toast(i18n::format(tr(L"Kitaplık tam alınamadı ({}). Eklenenler: {}"), {toWide(sum.error), totals}), true);
    else toast(i18n::format(tr(L"Kitaplık alındı: {}"), {totals}));
    notify();
    if (p->again) {
        p->again = false;
        kick(id);
    } else {
        schedule(*p);
    }
}

void startPull(const std::string& id) {
    Plugin* p = find(id);
    auto* ob = libsync::outbox();
    if (!p || !ob || !ob->hasPlugin(id) || !p->busy.empty()) return;
    auto job = std::make_shared<PullJob>();
    job->view.running = true;
    p->pull = job;
    p->busy = "pull";
    p->callError.clear();
    cancelTimer(*p);
    notify();
    const catmatch::Catalog catalog = activeCatalog();
    worker(*p).post([id, job, catalog](Worker& w) {
        libpull::Run run;
        run.call = [&w](const json& options) { return w.call("pullLibrary", json::array({options})); };
        run.cancelled = [job] { return job->cancelled.load(); };
        run.onPage = [id, job](const libpull::Page& page, int n) {
            {
                std::lock_guard lock(job->m);
                job->view.pages = n;
                job->view.progress = page.progress;
            }
            Dispatcher::post([] { notify(); });
        };
        run.write = [id, job, catalog](const libpull::Page& page) -> libpull::Totals {
            // The songs no local copy stands for (UI thread: the library), matched here, then written (UI thread).
            auto wanted = onUi<std::vector<libpull::PullTrack>>([&] {
                auto* box = libsync::outbox();
                if (!box || !box->hasPlugin(id)) return std::vector<libpull::PullTrack>{};
                LibraryTarget target;
                return libpull::Importer(target, *box->mappings(id)).wanted(page);
            });
            std::unordered_map<std::string, catalog::Track> matched;
            if (!wanted.empty()) {
                std::vector<svc::Song> songs;
                songs.reserve(wanted.size());
                for (const auto& t : wanted) {
                    svc::Song s;
                    s.title = t.title;
                    s.artists = t.artists;
                    s.album = t.album;
                    s.durationMs = t.durationMs;
                    s.serviceId = t.externalId;
                    s.addedAt = t.addedAtMs / 1000;
                    songs.push_back(std::move(s));
                }
                catmatch::Counters counters;
                auto results = catmatch::matchAll(songs, catalog, counters, job->cts.token());
                for (size_t i = 0; i < results.size() && i < wanted.size(); ++i) matched.emplace(wanted[i].key(), std::move(results[i].track));
            }
            if (job->cancelled) throw std::runtime_error("cancelled");
            return onUi<libpull::Totals>([&] {
                auto* box = libsync::outbox();
                if (!box || !box->hasPlugin(id)) return libpull::Totals{};
                LibraryTarget target;
                const libpull::Totals t = libpull::writePage(page, matched, target, *box, id);
                libsync::markDirty();
                ctx().library.notify();
                return t;
            });
        };
        const libpull::Outcome outcome = libpull::run(run);
        Dispatcher::post([id, outcome] { pullDone(id, outcome); });
    });
}

Plugin& entry(const std::string& id) {
    Plugin& p = g().plugins[id];
    p.id = id;
    return p;
}

} // namespace

plugins::Store& store() {
    auto& s = g();
    if (!s.store) s.store = std::make_unique<plugins::Store>(plugins::Store::defaultRoot());
    return *s.store;
}

void init() {
    auto& s = g();
    auto* ob = libsync::outbox();
    if (!ob) return;
    // The outbox follows the installed plugins: one installed while the app was closed starts now, one deleted by hand
    // is gone.
    std::vector<std::string> installed;
    for (const auto& inst : store().list()) {
        const std::string& id = inst.manifest.id;
        installed.push_back(id);
        if (!ob->hasPlugin(id)) ob->addPlugin(id);
        ob->setActive(id, inst.enabled);
        entry(id);
    }
    for (const auto& id : ob->plugins())
        if (std::find(installed.begin(), installed.end(), id) == installed.end()) ob->removePlugin(id);
    libsync::markDirty();

    libsync::onRecorded([] { recorded(); });
    Dispatcher::postDelayed(std::chrono::milliseconds(kStartDelayMs), [] {
        for (auto& [id, p] : g().plugins)
            if (eligible(id)) runCall(id, "getStatus");
        wakeAll();
    });
    ctx().persistHooks.push_back([] {
        auto& st = g();
        st.shuttingDown = true;
        for (auto& [id, p] : st.plugins) {
            cancelTimer(p);
            if (p.pull) {
                p.pull->cancelled = true;
                p.pull->cts.cancel();
            }
            if (p.worker) p.worker->cancel();
        }
        // The workers are left to end with the process (a call that was cancelled returns at once; its batch is
        // delivered again at the next start).
        for (auto& [id, p] : st.plugins)
            if (p.worker) new std::shared_ptr<Worker>(std::move(p.worker));   // never joined on the UI thread
    });
    ST_LOG_INFO(kTag, "{} plugin(s)", s.plugins.size());
}

std::optional<Info> get(const std::string& id) {
    const Plugin* p = find(id);
    if (!p) return std::nullopt;
    auto inst = store().get(id);
    if (!inst) return std::nullopt;
    Info info;
    info.installed = std::move(*inst);
    info.status = p->status;
    info.busy = p->busy;
    info.missingSettings = store().missingSettings(id);
    const auto& caps = info.installed.manifest.capabilities;
    info.canPull = std::find(caps.begin(), caps.end(), "library.pull") != caps.end();
    if (p->pull) {
        std::lock_guard lock(p->pull->m);
        info.pull = p->pull->view;
    }
    info.lastPull = p->lastPull;
    if (auto* ob = libsync::outbox()) {
        info.counts = ob->counts(id);
        info.lastError = ob->lastError(id);
        info.lastSuccessMs = ob->lastSuccessMs(id);
    }
    if (!p->callError.empty()) info.lastError = p->callError;
    return info;
}

std::vector<Info> list() {
    std::vector<Info> out;
    for (const auto& [id, p] : g().plugins)
        if (auto info = get(id)) out.push_back(std::move(*info));
    std::sort(out.begin(), out.end(), [](const Info& a, const Info& b) { return a.installed.installedMs < b.installed.installedMs; });
    return out;
}

void install(const std::filesystem::path& source, std::function<void(std::string, std::string)> done) {
    store();   // made on the UI thread
    static Lifetime life;
    async(
        Priority::High, life.ref(), [source] { return store().install(source); },
        [done = std::move(done)](Result<plugins::Manifest> r) {
            if (!r) return done("", r.errorMessage());
            const std::string id = r->id;
            Plugin& p = entry(id);
            p.removing = false;
            if (p.worker) p.worker->reload();   // an update: the new script on the next call
            p.status = {};
            if (auto* ob = libsync::outbox()) {
                if (!ob->hasPlugin(id)) ob->addPlugin(id);
                const auto inst = store().get(id);
                ob->setActive(id, inst && inst->enabled);
                libsync::markDirty();
            }
            ST_LOG_INFO(kTag, "installed {} {}", id, r->version);
            notify();
            done(id, "");
        });
}

void remove(const std::string& id) {
    Plugin* p = find(id);
    if (!p) return;
    p->removing = true;
    if (p->pull) {
        p->pull->cancelled = true;
        p->pull->cts.cancel();
    }
    p->busy = "remove";
    cancelTimer(*p);
    retire(*p);
    if (auto* ob = libsync::outbox()) {
        ob->removePlugin(id);
        libsync::markDirty();
    }
    notify();
    const auto inst = store().get(id);
    static Lifetime life;
    async(
        Priority::Low, life.ref(),
        [id, manifest = inst ? std::optional<plugins::Manifest>(inst->manifest) : std::nullopt] {
            // Its browser profile first (Android: the WebView profile "shadetube-plugin:<id>" is deleted; desktop: the
            // folder goes with the plugin's).
            if (manifest && manifest->webview && plugins::webViewBackend()) {
                try {
                    plugins::Host host(store(), *manifest, nullptr);
                    host.webviewClear(YoutubeExplode::CancellationToken{});
                } catch (const std::exception& e) {
                    ST_LOG_WARN(kTag, "{}: clearing its browser profile: {}", id, e.what());
                }
            }
            store().remove(id);
        },
        [id](Result<Unit> r) {
            if (!r) ST_LOG_WARN(kTag, "removing {}: {}", id, r.errorMessage());
            g().plugins.erase(id);
            notify();
        });
}

void setEnabled(const std::string& id, bool enabled) {
    Plugin* p = find(id);
    if (!p) return;
    store().setEnabled(id, enabled);
    if (auto* ob = libsync::outbox()) {
        ob->setActive(id, enabled);
        libsync::markDirty();
    }
    if (enabled) {
        runCall(id, "getStatus");
        wakeAll();
    } else {
        cancelTimer(*p);
    }
    notify();
}

void saveSettings(const std::string& id, const json& values) {
    Plugin* p = find(id);
    if (!p) return;
    store().setSettings(id, values);
    if (p->worker) p->worker->reload();
    p->status = {};
    notify();
    if (eligible(id)) {
        runCall(id, "getStatus");
        wakeAll();
    }
}

void syncNow(const std::string& id) {
    Plugin* p = find(id);
    auto* ob = libsync::outbox();
    if (!p || !ob) return;
    ob->retryNow(id, libsync::nowMs());
    kick(id);
    notify();
}

void pullLibrary(const std::string& id) {
    const auto info = get(id);
    if (!info || !info->canPull || !info->busy.empty() || !info->installed.enabled || !info->missingSettings.empty()) return;
    if (!(info->status.known && info->status.authenticated)) return;
    startPull(id);
}

void cancelPull(const std::string& id) {
    Plugin* p = find(id);
    if (!p || !p->pull) return;
    p->pull->cancelled = true;
    p->pull->cts.cancel();
    if (p->worker) p->worker->cancel();   // the page's call under way
}

void login(const std::string& id) { runCall(id, "login"); }
void logout(const std::string& id) { runCall(id, "logout"); }
void refreshStatus(const std::string& id) { runCall(id, "getStatus"); }

size_t retryFailed(const std::string& id) {
    auto* ob = libsync::outbox();
    if (!find(id) || !ob) return 0;
    const size_t n = ob->retryDeadLetters(id);
    if (n) {
        libsync::markDirty();
        kick(id);
    }
    notify();
    return n;
}

std::vector<plugins::LogEntry> logs(const std::string& id) {
    const Plugin* p = find(id);
    return p ? p->logs->entries() : std::vector<plugins::LogEntry>{};
}

void clearLogs(const std::string& id) {
    if (Plugin* p = find(id)) p->logs->clear();
}

void subscribe(Lifetime::Ref ref, std::function<void()> fn) { g().subscribers.emplace_back(std::move(ref), std::move(fn)); }

void networkChanged() {
    Dispatcher::post([] {
        auto& s = g();
        if (s.shuttingDown) return;
        if (s.networkTimer) Dispatcher::cancelDelayed(s.networkTimer);
        s.networkTimer = Dispatcher::postDelayed(std::chrono::milliseconds(kNetworkDelayMs), [] {
            g().networkTimer = 0;
            wakeAll();
        });
    });
}

} // namespace st::app::syncplugins

namespace st::app {
void initSyncPlugins() { syncplugins::init(); }
} // namespace st::app
