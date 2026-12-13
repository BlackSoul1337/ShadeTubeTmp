#pragma once
// The library sync outbox (docs/DEVELOPMENT.md 3.98): every change of the local library (a like, a new list, songs
// added to a list ...) becomes an event with a monotonic seq, a random UUIDv4 event_id and a timestamp, kept on disk
// (sync-outbox.json) until each installed sync plugin has taken it. ShadeTube itself never talks to any music service
// here: a plugin (src/plugins, a user-installed QuickJS script) gets the events in batches and says per event what
// became of it.
//
// Per plugin every event is pending -> in_flight -> acked | retry_scheduled | dead_letter:
//   - takeBatch() hands out the plugin's next events in seq order (at most Options::maxBatch, one batch in flight per
//     plugin). A retry that is not due yet holds the events after it back (a list's songs never arrive before the
//     list); acked and dead events are skipped.
//   - applyResult() files the plugin's answer: acked; retry (the plugin's retry_after_ms when it gave one, else
//     exponential backoff with jitter; dead_letter after Options::maxAttempts retries without retry_after_ms, or after
//     Options::maxThrottledAttempts with it: a rate limit during a big import must not kill events); failed
//     (dead_letter at once). An event
//     of the batch the answer doesn't mention is retried. external_id_updates are kept per plugin and merged into the
//     external_ids of that plugin's later batches (batchJson).
//   - failBatch() when the whole call failed (the script threw, the network is down).
//   - retryDeadLetters() ("retry failed" in Settings) puts the dead events back to pending.
// Each plugin starts at the seq the outbox was at when it was installed: no backfill of the library before.
// Plugins must be idempotent by event_id: an event in flight when the app closes is delivered again (at least once).
//
// Compaction: an event is dropped once every enabled plugin has acked it and no disabled plugin still needs it, and
// any event older than Options::maxAge (a plugin disabled for a month starts over from what is left). Options::maxEvents
// caps the file; the oldest events go first and each plugin that still needed one counts it as dropped.
//
// UI thread only (the owner, app/AppContext); a copy (cheap: payloads are shared) can be serialized on a worker. Times
// are wall-clock unix milliseconds given by the caller (tests pass their own). Tested by tests/syncoutbox.
#include "app/SyncPayload.h"

#include <nlohmann/json.hpp>

#include <filesystem>

#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace st::app::libsync {

enum class State { Pending, InFlight, Acked, RetryScheduled, DeadLetter };
const char* stateName(State s);   // "pending", "in_flight", "acked", "retry_scheduled", "dead_letter"

struct Event {
    std::string id;                  // UUIDv4 (event_id)
    uint64_t seq = 0;
    int64_t timestampMs = 0;
    std::string type;                // "track.like", ...
    std::shared_ptr<const Payload> payload;
};

// A plugin's own ids for local songs and lists: "<entity>\n<local_id>" -> provider -> external_id.
using Mappings = std::map<std::string, std::map<std::string, std::string>>;

struct Batch {
    std::string pluginId;
    std::vector<Event> events;
    std::shared_ptr<const Mappings> mappings;   // the plugin's ids at the time the batch was taken
    bool empty() const { return events.empty(); }
};

// The events of a batch as the plugin gets them: [{event_id, seq, type, timestamp_ms, payload}], the plugin's own ids
// merged into each song's and list's external_ids (its id wins over the one ShadeTube knows). Any thread.
nlohmann::json batchJson(const Batch& batch);

// A plugin's answer to syncBatch(events).
struct DeliveryResult {
    struct Retry {
        std::string id;
        std::string reason;
        std::optional<int64_t> retryAfterMs;
    };
    struct Failed {
        std::string id;
        std::string reason;
    };
    struct IdUpdate {
        std::string entity;      // "track" | "playlist"
        std::string localId;
        std::string provider;
        std::string externalId;  // empty: forget the mapping
    };
    std::vector<std::string> acked;
    std::vector<Retry> retry;
    std::vector<Failed> failed;
    std::vector<IdUpdate> idUpdates;

    // {acked: [id], retry: [{id, reason, retry_after_ms}], failed: [{id, reason}], external_id_updates: [{entity,
    // local_id, provider, external_id}]}. Missing lists are empty; nullopt (and *error) when the shape is wrong.
    static std::optional<DeliveryResult> fromJson(const nlohmann::json& j, std::string* error = nullptr);
};

struct Counts {
    size_t pending = 0;
    size_t inFlight = 0;
    size_t acked = 0;            // still in the outbox (compaction removes acked events)
    size_t retryScheduled = 0;
    size_t deadLetter = 0;
    uint64_t dropped = 0;        // events this plugin never got (the outbox's cap or age limit)
};

struct Options {
    size_t maxBatch = 25;
    int maxAttempts = 10;            // dead after this many retries without retry_after_ms (errors, no answer)
    int maxThrottledAttempts = 50;   // dead after this many retries with retry_after_ms (the service said when)
    std::chrono::milliseconds backoffFirst = std::chrono::seconds(10);
    std::chrono::milliseconds backoffCap = std::chrono::hours(1);
    double backoffJitter = 0.2;
    std::chrono::milliseconds maxRetryAfter = std::chrono::hours(24);   // a plugin's retry_after_ms is clamped to this
    std::chrono::milliseconds maxAge = std::chrono::hours(24 * 30);
    size_t maxEvents = 20000;
    size_t maxMappingsPerPlugin = 200000;
};

class Outbox {
public:
    explicit Outbox(Options options = {});

    const Options& options() const { return options_; }

    // Plugins. A new one starts at the next event (nothing recorded before it was installed).
    void addPlugin(const std::string& pluginId);
    void removePlugin(const std::string& pluginId);
    bool hasPlugin(const std::string& pluginId) const;
    void setActive(const std::string& pluginId, bool active);
    bool active(const std::string& pluginId) const;
    std::vector<std::string> plugins() const;

    // Whether anything would be recorded (a plugin is installed): the library makes its copies only then.
    bool wanted() const { return !plugins_.empty(); }

    // Records a change. Nothing when no plugin is installed. Compacts when over the cap.
    void append(std::vector<Record> records, int64_t nowMs);

    // The plugin's next events (empty when it has a batch in flight, is disabled, or nothing is due). They are
    // in_flight until applyResult / failBatch.
    Batch takeBatch(const std::string& pluginId, int64_t nowMs, size_t maxEvents = 0);
    void applyResult(const std::string& pluginId, const DeliveryResult& result, int64_t nowMs);
    // The whole batch failed: every in-flight event is retried (after retryAfterMs when given).
    void failBatch(const std::string& pluginId, const std::string& reason, int64_t nowMs,
                   std::optional<int64_t> retryAfterMs = std::nullopt);
    // Dead events back to pending; returns how many.
    size_t retryDeadLetters(const std::string& pluginId);
    // Scheduled retries due now (the network came back, the app started, "Şimdi senkronize et"); returns how many. Their
    // attempts stay counted.
    size_t retryNow(const std::string& pluginId, int64_t nowMs);

    Counts counts(const std::string& pluginId) const;
    State state(const std::string& pluginId, uint64_t seq) const;
    // When takeBatch could next return something: nowMs when something is due now, the time of the next retry,
    // nullopt when the plugin has nothing left (or is disabled, or has a batch in flight).
    std::optional<int64_t> nextDueMs(const std::string& pluginId, int64_t nowMs) const;
    std::string lastError(const std::string& pluginId) const;
    int64_t lastSuccessMs(const std::string& pluginId) const;
    std::shared_ptr<const Mappings> mappings(const std::string& pluginId) const;
    // Ids the plugin's library pull named (app/LibraryPull): kept as its external_id_updates would be.
    void addMappings(const std::string& pluginId, const std::vector<DeliveryResult::IdUpdate>& updates);

    void compact(int64_t nowMs);

    size_t size() const { return events_.size(); }
    uint64_t nextSeq() const { return nextSeq_; }
    const std::deque<Event>& events() const { return events_; }

    // sync-outbox.json. Builds the payloads' JSON: call on a copy off the UI thread. In-flight events are saved as due
    // (delivered again after a restart).
    nlohmann::json toJson() const;
    // Replaces the contents; false (and the outbox left empty) when the JSON is not an outbox.
    bool fromJson(const nlohmann::json& j);
    // Loads sync-outbox.json through core/SafeFile: a file that is not JSON, or is JSON but not an outbox, is moved aside
    // as <file>.corrupt and the previous save (<file>.old) is loaded instead, so the plugins' mappings survive. False =
    // nothing usable (the outbox is empty).
    bool load(const std::filesystem::path& file);

    static std::string newEventId();   // UUIDv4

private:
    struct Entry {
        State state = State::Pending;
        int attempts = 0;
        int throttled = 0;           // of the attempts, the retries with retry_after_ms
        int64_t nextMs = 0;          // retry_scheduled: when it is due
        std::string reason;          // the last retry / failure reason
    };
    struct Plugin {
        bool active = true;
        uint64_t fromSeq = 1;        // the first seq this plugin gets
        std::map<uint64_t, Entry> entries;   // no entry = pending
        std::shared_ptr<const Mappings> mappings = std::make_shared<Mappings>();
        std::string lastError;
        int64_t lastSuccessMs = 0;
        uint64_t dropped = 0;
        bool inFlight = false;
    };

    const Entry* entry(const Plugin& p, uint64_t seq) const;
    bool done(const Plugin& p, uint64_t seq) const;      // acked (or before the plugin's start)
    void retry(Plugin& p, Entry& e, const std::string& reason, std::optional<int64_t> retryAfterMs, int64_t nowMs);
    void updateMappings(Plugin& p, const std::vector<DeliveryResult::IdUpdate>& updates);
    void dropEvent(const Event& e);

    Options options_;
    std::deque<Event> events_;
    std::map<std::string, Plugin> plugins_;
    uint64_t nextSeq_ = 1;
};

} // namespace st::app::libsync
