#include "app/SyncOutbox.h"

#include "core/Backoff.h"
#include "core/SafeFile.h"

#include <algorithm>
#include <cstdio>
#include <random>
#include <set>
#include <unordered_map>

namespace st::app::libsync {

using nlohmann::json;

const char* stateName(State s) {
    switch (s) {
    case State::Pending: return "pending";
    case State::InFlight: return "in_flight";
    case State::Acked: return "acked";
    case State::RetryScheduled: return "retry_scheduled";
    case State::DeadLetter: return "dead_letter";
    }
    return "pending";
}

namespace {

std::optional<State> stateFromName(const std::string& s) {
    if (s == "pending") return State::Pending;
    if (s == "in_flight") return State::InFlight;
    if (s == "acked") return State::Acked;
    if (s == "retry_scheduled") return State::RetryScheduled;
    if (s == "dead_letter") return State::DeadLetter;
    return std::nullopt;
}

std::string mappingKey(const std::string& entity, const std::string& localId) { return entity + "\n" + localId; }

// external_ids of one song or list with the plugin's own ids over them.
void mergeIds(json& item, const std::string& entity, const Mappings& m) {
    if (!item.is_object()) return;
    auto id = item.find("local_id");
    if (id == item.end() || !id->is_string()) return;
    auto it = m.find(mappingKey(entity, id->get<std::string>()));
    if (it == m.end()) return;
    json& ids = item["external_ids"];
    if (!ids.is_object()) ids = json::object();
    for (const auto& [provider, external] : it->second) ids[provider] = external;
}

// An outbox saved by an earlier build: its songs' external_ids had the import URI under an older key, now source_uri.
void upgradePayload(json& payload) {
    if (!payload.is_object()) return;
    auto tracks = payload.find("tracks");
    if (tracks == payload.end() || !tracks->is_array()) return;
    static const char* const kOld = "spotify_uri";   // the key of builds before 94275ce
    for (json& t : *tracks) {
        if (!t.is_object()) continue;
        auto ids = t.find("external_ids");
        if (ids == t.end() || !ids->is_object()) continue;
        auto old = ids->find(kOld);
        if (old == ids->end()) continue;
        json value = std::move(*old);
        ids->erase(kOld);
        if (!ids->contains("source_uri")) (*ids)["source_uri"] = std::move(value);
    }
}

std::string str(const json& j, const char* key) {
    auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

} // namespace

json batchJson(const Batch& batch) {
    json out = json::array();
    const Mappings empty;
    const Mappings& m = batch.mappings ? *batch.mappings : empty;
    for (const auto& e : batch.events) {
        json payload = e.payload ? e.payload->value() : json::object();
        if (!m.empty() && payload.is_object()) {
            if (auto p = payload.find("playlist"); p != payload.end()) mergeIds(*p, "playlist", m);
            if (auto t = payload.find("tracks"); t != payload.end() && t->is_array())
                for (auto& track : *t) mergeIds(track, "track", m);
        }
        out.push_back(json{{"event_id", e.id},
                           {"seq", e.seq},
                           {"type", e.type},
                           {"timestamp_ms", e.timestampMs},
                           {"payload", std::move(payload)}});
    }
    return out;
}

std::optional<DeliveryResult> DeliveryResult::fromJson(const json& j, std::string* error) {
    auto fail = [&](const char* what) -> std::optional<DeliveryResult> {
        if (error) *error = what;
        return std::nullopt;
    };
    if (!j.is_object()) return fail("syncBatch must return an object");
    DeliveryResult r;
    auto list = [&](const char* key) -> const json* {
        auto it = j.find(key);
        if (it == j.end() || it->is_null()) return nullptr;
        return &*it;
    };
    if (const json* a = list("acked")) {
        if (!a->is_array()) return fail("acked must be an array");
        for (const auto& id : *a) {
            if (!id.is_string()) return fail("acked must hold event ids");
            r.acked.push_back(id.get<std::string>());
        }
    }
    if (const json* a = list("retry")) {
        if (!a->is_array()) return fail("retry must be an array");
        for (const auto& x : *a) {
            if (!x.is_object() || !x.contains("id") || !x["id"].is_string()) return fail("retry items need an id");
            Retry item{x["id"].get<std::string>(), str(x, "reason"), std::nullopt};
            if (auto ra = x.find("retry_after_ms"); ra != x.end() && ra->is_number())
                item.retryAfterMs = std::max<int64_t>(0, ra->get<int64_t>());
            r.retry.push_back(std::move(item));
        }
    }
    if (const json* a = list("failed")) {
        if (!a->is_array()) return fail("failed must be an array");
        for (const auto& x : *a) {
            if (!x.is_object() || !x.contains("id") || !x["id"].is_string()) return fail("failed items need an id");
            r.failed.push_back({x["id"].get<std::string>(), str(x, "reason")});
        }
    }
    if (const json* a = list("external_id_updates")) {
        if (!a->is_array()) return fail("external_id_updates must be an array");
        for (const auto& x : *a) {
            if (!x.is_object()) return fail("external_id_updates items must be objects");
            IdUpdate u{str(x, "entity"), str(x, "local_id"), str(x, "provider"), str(x, "external_id")};
            if ((u.entity != "track" && u.entity != "playlist") || u.localId.empty() || u.provider.empty())
                return fail("external_id_updates items need entity (track|playlist), local_id and provider");
            r.idUpdates.push_back(std::move(u));
        }
    }
    return r;
}

Outbox::Outbox(Options options) : options_(options) {}

std::string Outbox::newEventId() {
    thread_local std::mt19937_64 rng{[] {
        std::random_device rd;
        return (static_cast<uint64_t>(rd()) << 32) ^ rd();
    }()};
    uint64_t hi = rng(), lo = rng();
    hi = (hi & 0xFFFFFFFFFFFF0FFFull) | 0x0000000000004000ull;   // version 4
    lo = (lo & 0x3FFFFFFFFFFFFFFFull) | 0x8000000000000000ull;   // variant 10
    char buf[37];
    std::snprintf(buf, sizeof buf, "%08x-%04x-%04x-%04x-%012llx", static_cast<unsigned>(hi >> 32),
                  static_cast<unsigned>((hi >> 16) & 0xFFFF), static_cast<unsigned>(hi & 0xFFFF),
                  static_cast<unsigned>(lo >> 48), static_cast<unsigned long long>(lo & 0xFFFFFFFFFFFFull));
    return buf;
}

void Outbox::addPlugin(const std::string& pluginId) {
    if (plugins_.count(pluginId)) return;
    Plugin p;
    p.fromSeq = nextSeq_;
    plugins_.emplace(pluginId, std::move(p));
}

void Outbox::removePlugin(const std::string& pluginId) { plugins_.erase(pluginId); }

bool Outbox::hasPlugin(const std::string& pluginId) const { return plugins_.count(pluginId) != 0; }

void Outbox::setActive(const std::string& pluginId, bool active) {
    if (auto it = plugins_.find(pluginId); it != plugins_.end()) it->second.active = active;
}

bool Outbox::active(const std::string& pluginId) const {
    auto it = plugins_.find(pluginId);
    return it != plugins_.end() && it->second.active;
}

std::vector<std::string> Outbox::plugins() const {
    std::vector<std::string> out;
    for (const auto& [id, p] : plugins_) out.push_back(id);
    return out;
}

void Outbox::append(std::vector<Record> records, int64_t nowMs) {
    if (plugins_.empty()) return;
    for (auto& r : records) {
        if (r.type.empty() || !r.payload) continue;
        events_.push_back(Event{newEventId(), nextSeq_++, nowMs, std::move(r.type), std::move(r.payload)});
    }
    if (events_.size() > options_.maxEvents) compact(nowMs);
}

const Outbox::Entry* Outbox::entry(const Plugin& p, uint64_t seq) const {
    auto it = p.entries.find(seq);
    return it == p.entries.end() ? nullptr : &it->second;
}

bool Outbox::done(const Plugin& p, uint64_t seq) const {
    if (seq < p.fromSeq) return true;
    const Entry* e = entry(p, seq);
    return e && e->state == State::Acked;
}

Batch Outbox::takeBatch(const std::string& pluginId, int64_t nowMs, size_t maxEvents) {
    Batch batch;
    batch.pluginId = pluginId;
    auto it = plugins_.find(pluginId);
    if (it == plugins_.end()) return batch;
    Plugin& p = it->second;
    if (!p.active || p.inFlight) return batch;
    const size_t limit = maxEvents ? std::min(maxEvents, options_.maxBatch) : options_.maxBatch;
    for (const auto& ev : events_) {
        if (batch.events.size() >= limit) break;
        if (ev.seq < p.fromSeq) continue;
        auto en = p.entries.find(ev.seq);
        if (en != p.entries.end()) {
            const State s = en->second.state;
            if (s == State::Acked || s == State::DeadLetter) continue;
            if (s == State::RetryScheduled && en->second.nextMs > nowMs) break;   // keeps the order
        }
        batch.events.push_back(ev);
    }
    if (batch.events.empty()) return batch;
    for (const auto& ev : batch.events) p.entries[ev.seq].state = State::InFlight;
    p.inFlight = true;
    batch.mappings = p.mappings;
    return batch;
}

void Outbox::retry(Plugin& p, Entry& e, const std::string& reason, std::optional<int64_t> retryAfterMs, int64_t nowMs) {
    ++e.attempts;
    if (retryAfterMs) ++e.throttled;
    e.reason = reason;
    if (retryAfterMs ? e.throttled >= options_.maxThrottledAttempts : e.attempts - e.throttled >= options_.maxAttempts) {
        e.state = State::DeadLetter;
        p.lastError = reason;
        return;
    }
    int64_t wait;
    if (retryAfterMs)
        wait = std::min<int64_t>(*retryAfterMs, options_.maxRetryAfter.count());
    else
        wait = Backoff::delay(e.attempts - e.throttled - 1, options_.backoffFirst, options_.backoffCap, options_.backoffJitter).count();
    e.state = State::RetryScheduled;
    e.nextMs = nowMs + std::max<int64_t>(0, wait);
}

void Outbox::updateMappings(Plugin& p, const std::vector<DeliveryResult::IdUpdate>& updates) {
    if (updates.empty()) return;
    auto m = std::make_shared<Mappings>(*p.mappings);
    for (const auto& u : updates) {
        const std::string key = mappingKey(u.entity, u.localId);
        if (u.externalId.empty()) {
            if (auto it = m->find(key); it != m->end()) {
                it->second.erase(u.provider);
                if (it->second.empty()) m->erase(it);
            }
            continue;
        }
        if (m->size() >= options_.maxMappingsPerPlugin && !m->count(key)) continue;
        (*m)[key][u.provider] = u.externalId;
    }
    p.mappings = std::move(m);
}

void Outbox::applyResult(const std::string& pluginId, const DeliveryResult& result, int64_t nowMs) {
    auto it = plugins_.find(pluginId);
    if (it == plugins_.end()) return;
    Plugin& p = it->second;

    std::unordered_map<std::string, uint64_t> inFlight;   // event_id -> seq of this plugin's batch
    for (const auto& ev : events_) {
        if (ev.seq < p.fromSeq) continue;
        const Entry* e = entry(p, ev.seq);
        if (e && e->state == State::InFlight) inFlight.emplace(ev.id, ev.seq);
    }
    std::set<uint64_t> answered;
    std::vector<std::string> deletedLists;
    bool problems = false;

    for (const auto& id : result.acked) {
        auto f = inFlight.find(id);
        if (f == inFlight.end() || !answered.insert(f->second).second) continue;
        Entry& e = p.entries[f->second];
        e.state = State::Acked;
        e.reason.clear();
    }
    for (const auto& r : result.retry) {
        auto f = inFlight.find(r.id);
        if (f == inFlight.end() || !answered.insert(f->second).second) continue;
        retry(p, p.entries[f->second], r.reason.empty() ? "retry" : r.reason, r.retryAfterMs, nowMs);
        p.lastError = r.reason;
        problems = true;
    }
    for (const auto& r : result.failed) {
        auto f = inFlight.find(r.id);
        if (f == inFlight.end() || !answered.insert(f->second).second) continue;
        Entry& e = p.entries[f->second];
        ++e.attempts;
        e.state = State::DeadLetter;
        e.reason = r.reason.empty() ? "failed" : r.reason;
        p.lastError = e.reason;
        problems = true;
    }
    for (const auto& [id, seq] : inFlight) {
        if (answered.count(seq)) continue;
        retry(p, p.entries[seq], "not in the plugin's answer", std::nullopt, nowMs);
        p.lastError = "not in the plugin's answer";
        problems = true;
    }

    // A list the plugin has deleted needs no mapping any more.
    for (const auto& ev : events_) {
        if (ev.type != "playlist.delete" || !answered.count(ev.seq) || !ev.payload) continue;
        const Entry* e = entry(p, ev.seq);
        if (!e || e->state != State::Acked) continue;
        const json& v = ev.payload->value();
        if (v.contains("playlist") && v["playlist"].is_object())
            deletedLists.push_back(str(v["playlist"], "local_id"));
    }
    updateMappings(p, result.idUpdates);
    if (!deletedLists.empty()) {
        auto m = std::make_shared<Mappings>(*p.mappings);
        for (const auto& id : deletedLists) m->erase(mappingKey("playlist", id));
        p.mappings = std::move(m);
    }

    p.inFlight = false;
    if (!problems) {
        p.lastError.clear();
        p.lastSuccessMs = nowMs;
    } else if (!result.acked.empty()) {
        p.lastSuccessMs = nowMs;
    }
}

void Outbox::failBatch(const std::string& pluginId, const std::string& reason, int64_t nowMs,
                       std::optional<int64_t> retryAfterMs) {
    auto it = plugins_.find(pluginId);
    if (it == plugins_.end()) return;
    Plugin& p = it->second;
    for (auto& [seq, e] : p.entries)
        if (e.state == State::InFlight) retry(p, e, reason, retryAfterMs, nowMs);
    p.lastError = reason;
    p.inFlight = false;
}

size_t Outbox::retryDeadLetters(const std::string& pluginId) {
    auto it = plugins_.find(pluginId);
    if (it == plugins_.end()) return 0;
    size_t n = 0;
    for (auto e = it->second.entries.begin(); e != it->second.entries.end();) {
        if (e->second.state == State::DeadLetter) {
            e = it->second.entries.erase(e);
            ++n;
        } else {
            ++e;
        }
    }
    return n;
}

size_t Outbox::retryNow(const std::string& pluginId, int64_t nowMs) {
    auto it = plugins_.find(pluginId);
    if (it == plugins_.end()) return 0;
    size_t n = 0;
    for (auto& [seq, e] : it->second.entries)
        if (e.state == State::RetryScheduled && e.nextMs > nowMs) {
            e.nextMs = nowMs;
            ++n;
        }
    return n;
}

Counts Outbox::counts(const std::string& pluginId) const {
    Counts c;
    auto it = plugins_.find(pluginId);
    if (it == plugins_.end()) return c;
    const Plugin& p = it->second;
    c.dropped = p.dropped;
    for (const auto& ev : events_) {
        if (ev.seq < p.fromSeq) continue;
        const Entry* e = entry(p, ev.seq);
        switch (e ? e->state : State::Pending) {
        case State::Pending: ++c.pending; break;
        case State::InFlight: ++c.inFlight; break;
        case State::Acked: ++c.acked; break;
        case State::RetryScheduled: ++c.retryScheduled; break;
        case State::DeadLetter: ++c.deadLetter; break;
        }
    }
    return c;
}

State Outbox::state(const std::string& pluginId, uint64_t seq) const {
    auto it = plugins_.find(pluginId);
    if (it == plugins_.end()) return State::Pending;
    if (seq < it->second.fromSeq) return State::Acked;
    const Entry* e = entry(it->second, seq);
    return e ? e->state : State::Pending;
}

std::optional<int64_t> Outbox::nextDueMs(const std::string& pluginId, int64_t nowMs) const {
    auto it = plugins_.find(pluginId);
    if (it == plugins_.end()) return std::nullopt;
    const Plugin& p = it->second;
    if (!p.active || p.inFlight) return std::nullopt;
    for (const auto& ev : events_) {
        if (ev.seq < p.fromSeq) continue;
        const Entry* e = entry(p, ev.seq);
        if (!e || e->state == State::Pending) return nowMs;
        if (e->state == State::RetryScheduled) return std::max(nowMs, e->nextMs);   // the head blocks the rest
    }
    return std::nullopt;
}

std::string Outbox::lastError(const std::string& pluginId) const {
    auto it = plugins_.find(pluginId);
    return it == plugins_.end() ? std::string() : it->second.lastError;
}

int64_t Outbox::lastSuccessMs(const std::string& pluginId) const {
    auto it = plugins_.find(pluginId);
    return it == plugins_.end() ? 0 : it->second.lastSuccessMs;
}

void Outbox::addMappings(const std::string& pluginId, const std::vector<DeliveryResult::IdUpdate>& updates) {
    if (auto it = plugins_.find(pluginId); it != plugins_.end()) updateMappings(it->second, updates);
}

std::shared_ptr<const Mappings> Outbox::mappings(const std::string& pluginId) const {
    auto it = plugins_.find(pluginId);
    return it == plugins_.end() ? std::make_shared<const Mappings>() : it->second.mappings;
}

void Outbox::dropEvent(const Event& ev) {
    for (auto& [id, p] : plugins_) {
        if (!done(p, ev.seq)) {
            const Entry* e = entry(p, ev.seq);
            if (!e || e->state != State::DeadLetter) ++p.dropped;
        }
        p.entries.erase(ev.seq);
    }
}

void Outbox::compact(int64_t nowMs) {
    const int64_t oldest = nowMs - options_.maxAge.count();
    // An event of a batch in flight always stays until its answer: dropping it would end "one batch in flight" (the
    // plugin's flag is worked out from its entries) and the answer would then be applied to the next batch.
    auto inFlight = [&](const Event& ev) {
        for (const auto& [id, p] : plugins_) {
            if (!p.inFlight) continue;
            const Entry* e = entry(p, ev.seq);
            if (e && e->state == State::InFlight) return true;
        }
        return false;
    };
    auto removable = [&](const Event& ev) {
        if (inFlight(ev)) return false;
        if (ev.timestampMs < oldest) return true;
        for (const auto& [id, p] : plugins_)
            if (!done(p, ev.seq)) return false;   // enabled or not: a disabled plugin keeps it until maxAge
        return true;
    };
    std::deque<Event> kept;
    for (auto& ev : events_) {
        if (removable(ev))
            dropEvent(ev);
        else
            kept.push_back(std::move(ev));
    }
    // Over the cap: the oldest go, except those in flight (at most 25 a plugin; they go once answered).
    size_t excess = kept.size() > options_.maxEvents ? kept.size() - options_.maxEvents : 0;
    if (excess) {
        std::deque<Event> capped;
        for (auto& ev : kept) {
            if (excess && !inFlight(ev)) {
                dropEvent(ev);
                --excess;
            } else {
                capped.push_back(std::move(ev));
            }
        }
        kept = std::move(capped);
    }
    events_ = std::move(kept);
    for (auto& [id, p] : plugins_) {
        bool any = false;
        for (const auto& [seq, e] : p.entries)
            if (e.state == State::InFlight) any = true;
        p.inFlight = any;
    }
}

json Outbox::toJson() const {
    json events = json::array();
    for (const auto& ev : events_)
        events.push_back(json{{"event_id", ev.id},
                              {"seq", ev.seq},
                              {"timestamp_ms", ev.timestampMs},
                              {"type", ev.type},
                              {"payload", ev.payload ? ev.payload->value() : json::object()}});
    json plugins = json::object();
    for (const auto& [id, p] : plugins_) {
        json entries = json::array();
        for (const auto& [seq, e] : p.entries) {
            State s = e.state;
            int64_t next = e.nextMs;
            if (s == State::InFlight) {
                if (e.attempts == 0) continue;   // pending again
                s = State::RetryScheduled;
                next = 0;
            }
            entries.push_back(json{{"seq", seq},
                                   {"state", stateName(s)},
                                   {"attempts", e.attempts},
                                   {"throttled", e.throttled},
                                   {"next_ms", next},
                                   {"reason", e.reason}});
        }
        json mappings = json::object();
        for (const auto& [key, providers] : *p.mappings) {
            const auto nl = key.find('\n');
            if (nl == std::string::npos) continue;
            mappings[key.substr(0, nl)][key.substr(nl + 1)] = providers;
        }
        plugins[id] = json{{"active", p.active},
                           {"from_seq", p.fromSeq},
                           {"entries", std::move(entries)},
                           {"mappings", std::move(mappings)},
                           {"last_error", p.lastError},
                           {"last_success_ms", p.lastSuccessMs},
                           {"dropped", p.dropped}};
    }
    return json{{"version", 1}, {"next_seq", nextSeq_}, {"events", std::move(events)}, {"plugins", std::move(plugins)}};
}

bool Outbox::load(const std::filesystem::path& file) {
    // The check loads it: the last accepted copy stays loaded.
    bool ok = false;
    safefile::readJson(file, [&](const json& j) { return ok = fromJson(j); });
    if (!ok) fromJson(json{{"version", 1}, {"next_seq", 1}, {"events", json::array()}, {"plugins", json::object()}});
    return ok;
}

bool Outbox::fromJson(const json& j) {
    events_.clear();
    plugins_.clear();
    nextSeq_ = 1;
    try {
        if (!j.is_object() || j.value("version", 0) != 1) return false;
        uint64_t next = j.value("next_seq", uint64_t{1});
        std::deque<Event> events;
        uint64_t last = 0;
        for (const auto& e : j.at("events")) {
            Event ev;
            ev.id = e.at("event_id").get<std::string>();
            ev.seq = e.at("seq").get<uint64_t>();
            ev.timestampMs = e.value("timestamp_ms", int64_t{0});
            ev.type = e.at("type").get<std::string>();
            json payload = e.value("payload", json::object());
            upgradePayload(payload);
            ev.payload = std::make_shared<Payload>(std::move(payload));
            if (ev.seq <= last) return false;   // seqs only grow
            last = ev.seq;
            events.push_back(std::move(ev));
        }
        next = std::max(next, last + 1);
        std::map<std::string, Plugin> plugins;
        for (const auto& [id, pj] : j.at("plugins").items()) {
            Plugin p;
            p.active = pj.value("active", true);
            p.fromSeq = pj.value("from_seq", next);
            p.lastError = pj.value("last_error", std::string());
            p.lastSuccessMs = pj.value("last_success_ms", int64_t{0});
            p.dropped = pj.value("dropped", uint64_t{0});
            const json entries = pj.value("entries", json::array());
            for (const auto& ej : entries) {
                auto s = stateFromName(ej.value("state", std::string()));
                if (!s || *s == State::Pending || *s == State::InFlight) continue;
                Entry e;
                e.state = *s;
                e.attempts = ej.value("attempts", 0);
                e.throttled = std::clamp(ej.value("throttled", 0), 0, e.attempts);
                e.nextMs = ej.value("next_ms", int64_t{0});
                e.reason = ej.value("reason", std::string());
                p.entries[ej.at("seq").get<uint64_t>()] = std::move(e);
            }
            auto m = std::make_shared<Mappings>();
            const json mappings = pj.value("mappings", json::object());
            for (const auto& [entity, locals] : mappings.items())
                for (const auto& [localId, providers] : locals.items())
                    for (const auto& [provider, external] : providers.items())
                        if (external.is_string()) (*m)[mappingKey(entity, localId)][provider] = external.get<std::string>();
            p.mappings = std::move(m);
            plugins.emplace(id, std::move(p));
        }
        events_ = std::move(events);
        plugins_ = std::move(plugins);
        nextSeq_ = next;
        return true;
    } catch (const std::exception&) {
        events_.clear();
        plugins_.clear();
        nextSeq_ = 1;
        return false;
    }
}

} // namespace st::app::libsync
