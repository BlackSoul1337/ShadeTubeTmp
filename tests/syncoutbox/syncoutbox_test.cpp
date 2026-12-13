// syncoutbox_test: checks for the library sync outbox (app/SyncOutbox, app/SyncPayload; docs/DEVELOPMENT.md 3.98).
//
//   payload    : the JSON of songs and lists (external_ids from the song's own id, null for what is unknown),
//                positions, events cut at 100 songs
//   queue      : seq order, batches of at most 25, one batch in flight, only events after the plugin was installed
//   backoff    : retries wait longer each time, retry_after_ms wins, a later event waits behind a retry, dead letter
//                after the last attempt, "failed" at once, "retry failed" puts them back, events missing from the answer
//   plugins    : two plugins keep their own states; a disabled one gets nothing and keeps its events
//   mappings   : external_id_updates go into the external_ids of that plugin's later batches only; a deleted list's
//                mapping goes with it
//   compaction : acked by every plugin, older than the age limit, the cap
//   file       : toJson / fromJson round trip (in-flight events come back due), a damaged file, load() falling back
//                to .old
//   result     : DeliveryResult::fromJson shapes
//   perf       : a 5000-song import
// Offline, no files.
#include "app/SyncOutbox.h"
#include "core/SafeFile.h"

#include "../common/TestPlatform.h"

#include <chrono>
#include <filesystem>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

using namespace st;
using namespace st::app;
using namespace st::app::libsync;
using nlohmann::json;

static int g_failures = 0;
#define CHECK(cond)                                                                                                \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                                          \
            ++g_failures;                                                                                          \
        }                                                                                                          \
    } while (0)

static catalog::Track song(const std::string& id, const std::string& name = "Song", const std::string& video = "") {
    catalog::Track t;
    t.id = id;
    t.videoId = video;
    t.name = name;
    t.artists = {{"a1", "Artist One"}, {"a2", "Artist Two"}};
    t.album.name = "Album";
    t.durationMs = 200000;
    return t;
}

static catalog::Playlist list(const std::string& id, const std::string& name) {
    catalog::Playlist p;
    p.id = id;
    p.name = name;
    return p;
}

static std::vector<Record> one(Record r) { return {std::move(r)}; }

static Options fast() {
    Options o;
    o.backoffFirst = std::chrono::milliseconds(1000);
    o.backoffCap = std::chrono::milliseconds(60000);
    o.backoffJitter = 0;
    o.maxAttempts = 4;
    return o;
}

static DeliveryResult ackAll(const Batch& b) {
    DeliveryResult r;
    for (const auto& e : b.events) r.acked.push_back(e.id);
    return r;
}

static void testThrottled() {
    std::printf("throttled\n");
    Options o = fast();
    o.maxThrottledAttempts = 6;
    Outbox box(o);
    box.addPlugin("p");
    const auto t = song("yt:x");
    box.append(libsync::likes(true, {&t}), 0);
    int64_t now = 0;
    // Five rate limits with retry_after_ms (more than maxAttempts 4): still waiting, at the time the service gave.
    for (int i = 0; i < 5; ++i) {
        Batch b = box.takeBatch("p", now);
        CHECK(b.events.size() == 1);
        DeliveryResult r;
        r.retry.push_back({b.events[0].id, "429", 1000});
        box.applyResult("p", r, now);
        CHECK(box.state("p", 1) == State::RetryScheduled);
        CHECK(*box.nextDueMs("p", now) == now + 1000);
        now += 1000;
    }
    // The count survives the file.
    Outbox again(o);
    CHECK(again.fromJson(box.toJson()));
    Batch b = again.takeBatch("p", now);
    DeliveryResult r;
    r.retry.push_back({b.events[0].id, "429", 1000});
    again.applyResult("p", r, now);
    CHECK(again.state("p", 1) == State::DeadLetter);   // the sixth
}

static void testPayload() {
    std::printf("payload\n");
    const auto yt = song("yt:abc123", "YT song");
    const auto mb = song("0f1e2d3c-4b5a-6978-8796-a5b4c3d2e1f0", "MB song", "vid42");
    const auto sp = song("spotify:track:4uLU6hMCjMI75M1A2tKUQC", "Imported");
    auto local = song("local:00ff00ff00ff00ff", "");
    local.artists.clear();
    local.album.name.clear();
    local.durationMs = 0;

    const json y = trackJson(yt);
    CHECK(y["local_id"] == "yt:abc123");
    CHECK(y["title"] == "YT song");
    CHECK(y["artists"] == json::array({"Artist One", "Artist Two"}));
    CHECK(y["album"] == "Album");
    CHECK(y["duration_ms"] == 200000);
    CHECK(y["isrc"].is_null());
    CHECK(y["external_ids"]["ytm"] == "abc123");
    CHECK(y["external_ids"]["musicbrainz"].is_null());
    CHECK(y["external_ids"]["spotify_uri"].is_null());

    const json m = trackJson(mb);
    CHECK(m["external_ids"]["musicbrainz"] == "0f1e2d3c-4b5a-6978-8796-a5b4c3d2e1f0");
    CHECK(m["external_ids"]["ytm"] == "vid42");

    const json s = trackJson(sp);
    CHECK(s["external_ids"]["spotify_uri"] == "spotify:track:4uLU6hMCjMI75M1A2tKUQC");
    CHECK(s["external_ids"]["ytm"].is_null());

    const json l = trackJson(local);
    CHECK(l["title"].is_null());
    CHECK(l["album"].is_null());
    CHECK(l["duration_ms"].is_null());
    CHECK(l["artists"].is_array() && l["artists"].empty());
    CHECK(l["external_ids"]["ytm"].is_null() && l["external_ids"]["musicbrainz"].is_null());

    auto p = list("local:1", "Road");
    const json pj = playlistJson(p);
    CHECK(pj["local_id"] == "local:1" && pj["name"] == "Road" && pj["description"].is_null());
    CHECK(pj["external_ids"].is_object());

    auto likes = libsync::likes(true, {&yt, &mb});
    CHECK(likes.size() == 1 && likes[0].type == "track.like");
    CHECK(likes[0].payload->value()["tracks"].size() == 2);
    CHECK(!likes[0].payload->value()["tracks"][0].contains("position"));
    CHECK(libsync::likes(false, {&yt})[0].type == "track.unlike");

    const auto ren = playlistRenamed(p, "Old");
    CHECK(ren.type == "playlist.rename" && ren.payload->value()["previous_name"] == "Old");
    const auto upd = playlistUpdated(p, "");
    CHECK(upd.type == "playlist.update" && upd.payload->value()["previous_description"].is_null());
    CHECK(playlistCreated(p).type == "playlist.create");
    CHECK(playlistDeleted(p).payload->value()["playlist"]["local_id"] == "local:1");

    // 250 songs: three events (100, 100, 50) with their positions.
    std::vector<catalog::Track> many;
    for (int i = 0; i < 250; ++i) many.push_back(song("yt:v" + std::to_string(i)));
    std::vector<std::pair<int, const catalog::Track*>> items;
    for (int i = 0; i < 250; ++i) items.emplace_back(10 + i, &many[i]);
    auto added = itemsAdded(p, items);
    CHECK(added.size() == 3);
    CHECK(added[0].payload->value()["tracks"].size() == 100);
    CHECK(added[2].payload->value()["tracks"].size() == 50);
    CHECK(added[1].payload->value()["tracks"][0]["position"] == 110);
    CHECK(added[2].payload->value()["playlist"]["name"] == "Road");
    // Removing 250 songs: each event's positions are in the list as left by the events before it.
    std::vector<std::pair<int, const catalog::Track*>> every;
    for (int i = 0; i < 250; ++i) every.emplace_back(2 * i, &many[i]);   // songs 0, 2, 4, ... of a 500-song list
    auto removed = itemsRemoved(p, every);
    CHECK(removed.size() == 3);
    CHECK(removed[0].payload->value()["tracks"][0]["position"] == 0);
    CHECK(removed[0].payload->value()["tracks"][99]["position"] == 198);
    CHECK(removed[1].payload->value()["tracks"][0]["position"] == 100);   // was 200, 100 songs before it are gone
    CHECK(removed[2].payload->value()["tracks"][0]["position"] == 200);   // was 400
    // Copies: changing the source afterwards changes nothing.
    auto lazy = itemsRemoved(p, {{3, &many[0]}});
    many[0].name = "Changed";
    p.name = "Renamed";
    CHECK(lazy[0].type == "playlist.remove_items");
    CHECK(lazy[0].payload->value()["tracks"][0]["title"] == "Song");
    CHECK(lazy[0].payload->value()["tracks"][0]["position"] == 3);
    CHECK(lazy[0].payload->value()["playlist"]["name"] == "Road");

    const auto re = reordered(p, {song("yt:b"), song("yt:a")});
    CHECK(re.type == "playlist.reorder" && re.payload->value()["tracks"][0]["local_id"] == "yt:b");
}

static void testQueue() {
    std::printf("queue\n");
    Outbox box(fast());
    const auto t = song("yt:x");
    box.append(libsync::likes(true, {&t}), 1000);
    CHECK(box.size() == 0);   // no plugin: nothing recorded
    CHECK(!box.wanted());

    box.addPlugin("p");
    CHECK(box.wanted());
    for (int i = 0; i < 30; ++i) box.append(libsync::likes(i % 2 == 0, {&t}), 1000 + i);
    CHECK(box.size() == 30);
    CHECK(box.events().front().seq == 1 && box.events().back().seq == 30);
    std::set<std::string> ids;
    for (const auto& e : box.events()) {
        ids.insert(e.id);
        CHECK(e.id.size() == 36 && e.id[14] == '4');
        const char v = e.id[19];
        CHECK(v == '8' || v == '9' || v == 'a' || v == 'b');
    }
    CHECK(ids.size() == 30);
    CHECK(box.counts("p").pending == 30);

    Batch b = box.takeBatch("p", 2000);
    CHECK(b.events.size() == 25);
    CHECK(b.events.front().seq == 1 && b.events.back().seq == 25);
    CHECK(box.takeBatch("p", 2000).empty());   // one batch in flight
    CHECK(box.counts("p").inFlight == 25);
    CHECK(box.state("p", 1) == State::InFlight);
    CHECK(!box.nextDueMs("p", 2000));

    const json j = batchJson(b);
    CHECK(j.size() == 25);
    CHECK(j[0]["event_id"] == b.events[0].id && j[0]["seq"] == 1 && j[0]["type"] == "track.like");
    CHECK(j[0]["timestamp_ms"] == 1000 && j[0]["payload"]["tracks"][0]["local_id"] == "yt:x");

    box.applyResult("p", ackAll(b), 2100);
    CHECK(box.counts("p").acked == 25 && box.counts("p").pending == 5);
    CHECK(box.lastError("p").empty() && box.lastSuccessMs("p") == 2100);
    b = box.takeBatch("p", 2200, 3);
    CHECK(b.events.size() == 3 && b.events[0].seq == 26);
    box.applyResult("p", ackAll(b), 2300);
    CHECK(*box.nextDueMs("p", 2400) == 2400);

    // A plugin installed later starts at the next event.
    box.addPlugin("late");
    CHECK(box.takeBatch("late", 2500).empty());
    box.append(one(playlistCreated(list("local:9", "New"))), 2600);
    b = box.takeBatch("late", 2700);
    CHECK(b.events.size() == 1 && b.events[0].seq == 31);
}

static void testBackoff() {
    std::printf("backoff\n");
    Outbox box(fast());
    box.addPlugin("p");
    const auto t = song("yt:x");
    for (int i = 0; i < 3; ++i) box.append(libsync::likes(true, {&t}), 0);

    Batch b = box.takeBatch("p", 0);
    CHECK(b.events.size() == 3);
    DeliveryResult r;
    r.acked = {b.events[1].id};
    r.retry.push_back({b.events[0].id, "rate limited", std::nullopt});
    r.failed.push_back({b.events[2].id, "unknown song"});
    box.applyResult("p", r, 10000);
    CHECK(box.state("p", 1) == State::RetryScheduled);
    CHECK(box.state("p", 2) == State::Acked);
    CHECK(box.state("p", 3) == State::DeadLetter);
    CHECK(box.lastError("p") == "unknown song" || box.lastError("p") == "rate limited");
    CHECK(*box.nextDueMs("p", 10000) == 11000);   // first wait: 1 s
    CHECK(box.takeBatch("p", 10500).empty());     // not due yet

    // Due: retried again, the wait doubles.
    b = box.takeBatch("p", 11000);
    CHECK(b.events.size() == 1 && b.events[0].seq == 1);
    box.failBatch("p", "network down", 11000);
    CHECK(*box.nextDueMs("p", 11000) == 13000);
    CHECK(box.lastError("p") == "network down");
    // The plugin's retry_after_ms wins over the backoff.
    b = box.takeBatch("p", 13000);
    r = {};
    r.retry.push_back({b.events[0].id, "429", 60000});
    box.applyResult("p", r, 13000);
    CHECK(*box.nextDueMs("p", 13000) == 73000);
    // A retry with retry_after_ms does not count toward maxAttempts: the third plain retry waits (4 s) ...
    b = box.takeBatch("p", 73000);
    r = {};
    r.retry.push_back({b.events[0].id, "server error", std::nullopt});
    box.applyResult("p", r, 73000);
    CHECK(box.state("p", 1) == State::RetryScheduled);
    CHECK(*box.nextDueMs("p", 73000) == 77000);
    // retryNow (the network came back): due at once, its attempts still counted.
    CHECK(box.retryNow("p", 74000) == 1);
    CHECK(*box.nextDueMs("p", 74000) == 74000);
    CHECK(box.retryNow("p", 74000) == 0);
    CHECK(box.retryNow("nobody", 74000) == 0);
    // ... and the fourth plain one (maxAttempts 4) is dead.
    b = box.takeBatch("p", 77000);
    r = {};
    r.retry.push_back({b.events[0].id, "still failing", std::nullopt});
    box.applyResult("p", r, 77000);
    CHECK(box.state("p", 1) == State::DeadLetter);
    CHECK(box.counts("p").deadLetter == 2);
    CHECK(!box.nextDueMs("p", 77000));

    // "Retry failed": both back to pending, delivered again.
    CHECK(box.retryDeadLetters("p") == 2);
    CHECK(box.counts("p").pending == 2);
    b = box.takeBatch("p", 80000);
    CHECK(b.events.size() == 2 && b.events[0].seq == 1 && b.events[1].seq == 3);

    // An event the answer doesn't mention is retried.
    r = {};
    r.acked = {b.events[0].id};
    box.applyResult("p", r, 80000);
    CHECK(box.state("p", 1) == State::Acked);
    CHECK(box.state("p", 3) == State::RetryScheduled);
    CHECK(box.lastError("p") == "not in the plugin's answer");

    // A retry that isn't due holds back the events after it (order).
    box.append(one(playlistCreated(list("local:2", "L"))), 80000);
    CHECK(box.takeBatch("p", 80100).empty());
    b = box.takeBatch("p", 81000);
    CHECK(b.events.size() == 2 && b.events[0].seq == 3 && b.events[1].seq == 4);
    // Answers for unknown ids are ignored.
    r = ackAll(b);
    r.acked.push_back("not-an-event");
    box.applyResult("p", r, 81000);
    CHECK(box.counts("p").acked == 4 && box.counts("p").pending == 0);

    // The backoff grows to the cap.
    Options o = fast();
    o.maxAttempts = 100;
    Outbox capped(o);
    capped.addPlugin("p");
    capped.append(libsync::likes(true, {&t}), 0);
    int64_t now = 0;
    for (int i = 0; i < 12; ++i) {
        b = capped.takeBatch("p", now);
        CHECK(b.events.size() == 1);
        capped.failBatch("p", "x", now);
        now = *capped.nextDueMs("p", now);
    }
    b = capped.takeBatch("p", now);
    capped.failBatch("p", "x", now);
    CHECK(*capped.nextDueMs("p", now) - now == 60000);
}

static void testPlugins() {
    std::printf("plugins\n");
    Outbox box(fast());
    box.addPlugin("a");
    box.addPlugin("b");
    const auto t = song("yt:x");
    for (int i = 0; i < 4; ++i) box.append(libsync::likes(true, {&t}), 0);
    Batch a = box.takeBatch("a", 0);
    Batch b = box.takeBatch("b", 0);
    CHECK(a.events.size() == 4 && b.events.size() == 4);
    box.applyResult("a", ackAll(a), 1);
    box.failBatch("b", "offline", 1);
    CHECK(box.counts("a").acked == 4 && box.counts("b").retryScheduled == 4);
    CHECK(box.lastError("a").empty() && box.lastError("b") == "offline");
    CHECK(box.size() == 4);   // b still needs them
    box.compact(2);
    CHECK(box.size() == 4);

    // Disabled: nothing handed out, its events kept.
    box.setActive("b", false);
    CHECK(!box.active("b"));
    CHECK(box.takeBatch("b", 100000).empty());
    CHECK(!box.nextDueMs("b", 100000));
    box.compact(100000);
    CHECK(box.size() == 4);
    box.setActive("b", true);
    b = box.takeBatch("b", 100000);
    CHECK(b.events.size() == 4);
    box.applyResult("b", ackAll(b), 100000);
    box.compact(100001);
    CHECK(box.size() == 0);
    CHECK(box.counts("a").acked == 0 && box.counts("b").acked == 0);

    // Removing a plugin.
    box.append(libsync::likes(true, {&t}), 200000);
    box.removePlugin("b");
    CHECK(!box.hasPlugin("b"));
    CHECK(box.plugins() == std::vector<std::string>{"a"});
    CHECK(box.counts("b").pending == 0);
}

static void testMappings() {
    std::printf("mappings\n");
    Outbox box(fast());
    box.addPlugin("a");
    box.addPlugin("b");
    const auto t = song("yt:abc");
    const auto pl = list("local:7", "Mix");
    box.append(one(playlistCreated(pl)), 0);
    box.append(itemsAdded(pl, {{0, &t}}), 0);

    Batch a = box.takeBatch("a", 0, 1);
    DeliveryResult r = ackAll(a);
    r.idUpdates.push_back({"playlist", "local:7", "acme", "PL-1"});
    r.idUpdates.push_back({"track", "yt:abc", "acme", "TR-9"});
    r.idUpdates.push_back({"track", "yt:abc", "ytm", "override"});
    box.applyResult("a", r, 1);
    CHECK(box.mappings("a")->size() == 2);

    // a's next batch: its ids merged in; b's: untouched.
    a = box.takeBatch("a", 2);
    const json ja = batchJson(a);
    CHECK(ja.size() == 1);
    CHECK(ja[0]["payload"]["playlist"]["external_ids"]["acme"] == "PL-1");
    CHECK(ja[0]["payload"]["tracks"][0]["external_ids"]["acme"] == "TR-9");
    CHECK(ja[0]["payload"]["tracks"][0]["external_ids"]["ytm"] == "override");   // the plugin's id wins
    CHECK(ja[0]["payload"]["tracks"][0]["external_ids"].contains("musicbrainz"));
    // The stored payload itself is not changed.
    CHECK(a.events[0].payload->value()["tracks"][0]["external_ids"]["ytm"] == "abc");
    Batch b = box.takeBatch("b", 2);
    const json jb = batchJson(b);
    CHECK(!jb[0]["payload"]["playlist"]["external_ids"].contains("acme"));
    CHECK(!jb[1]["payload"]["tracks"][0]["external_ids"].contains("acme"));
    box.applyResult("b", ackAll(b), 3);

    // Empty external_id forgets one; an acked playlist.delete drops the list's mapping.
    r = ackAll(a);
    r.idUpdates.push_back({"track", "yt:abc", "ytm", ""});
    box.applyResult("a", r, 3);
    CHECK(box.mappings("a")->at("track\nyt:abc").count("ytm") == 0);
    box.append(one(playlistDeleted(pl)), 4);
    a = box.takeBatch("a", 5);
    CHECK(batchJson(a)[0]["payload"]["playlist"]["external_ids"]["acme"] == "PL-1");   // still known when it goes out
    box.applyResult("a", ackAll(a), 5);
    CHECK(box.mappings("a")->count("playlist\nlocal:7") == 0);
    CHECK(box.mappings("a")->count("track\nyt:abc") == 1);

    // A batch taken before an update keeps its snapshot.
    box.append(libsync::likes(true, {&t}), 6);
    a = box.takeBatch("a", 6);
    auto before = a.mappings;
    r = ackAll(a);
    r.idUpdates.push_back({"track", "yt:abc", "acme", "TR-10"});
    box.applyResult("a", r, 7);
    CHECK(before->at("track\nyt:abc").at("acme") == "TR-9");
    CHECK(box.mappings("a")->at("track\nyt:abc").at("acme") == "TR-10");
}

static void testCompaction() {
    std::printf("compaction\n");
    Options o = fast();
    o.maxAge = std::chrono::milliseconds(1000);
    o.maxEvents = 10;
    Outbox box(o);
    box.addPlugin("p");
    const auto t = song("yt:x");
    for (int i = 0; i < 5; ++i) box.append(libsync::likes(true, {&t}), 0);
    Batch b = box.takeBatch("p", 0, 2);
    box.applyResult("p", ackAll(b), 0);
    box.compact(10);
    CHECK(box.size() == 3 && box.events().front().seq == 3);
    // Older than the age limit: gone, counted as dropped.
    box.compact(5000);
    CHECK(box.size() == 0);
    CHECK(box.counts("p").dropped == 3);
    // The cap: the oldest go.
    for (int i = 0; i < 15; ++i) box.append(libsync::likes(true, {&t}), 6000);
    CHECK(box.size() == 10);
    CHECK(box.events().front().seq == 11);
    CHECK(box.counts("p").dropped == 8);
    CHECK(box.nextSeq() == 21);
    // Dead letters stay (for "retry failed") until the age limit.
    b = box.takeBatch("p", 6000, 1);
    DeliveryResult r;
    r.failed.push_back({b.events[0].id, "no"});
    box.applyResult("p", r, 6000);
    box.compact(6100);
    CHECK(box.size() == 10);

    // The cap never drops a batch in flight: still one batch at a time, and its answer acks it.
    {
        Options c = fast();
        c.maxEvents = 3;
        Outbox cap(c);
        cap.addPlugin("p");
        for (int i = 0; i < 3; ++i) cap.append(libsync::likes(true, {&t}), 0);
        Batch first = cap.takeBatch("p", 0, 2);
        CHECK(first.events.size() == 2);
        for (int i = 0; i < 3; ++i) cap.append(libsync::likes(true, {&t}), 1);
        cap.compact(2);
        CHECK(cap.size() == 3);
        CHECK(cap.counts("p").inFlight == 2);
        CHECK(cap.takeBatch("p", 2).empty());   // the first batch is still out
        cap.applyResult("p", ackAll(first), 3);
        CHECK(cap.counts("p").acked == 2 && cap.counts("p").retryScheduled == 0);
    }
}

static void testFile() {
    std::printf("file\n");
    Outbox box(fast());
    box.addPlugin("a");
    box.addPlugin("b");
    const auto t = song("yt:abc", "Song \"quoted\" ü");
    const auto pl = list("local:7", "Mix");
    box.append(libsync::likes(true, {&t}), 100);
    box.append(one(playlistCreated(pl)), 200);
    box.append(itemsAdded(pl, {{0, &t}}), 300);
    Batch a = box.takeBatch("a", 400, 1);
    DeliveryResult r = ackAll(a);
    r.idUpdates.push_back({"track", "yt:abc", "acme", "TR-9"});
    box.applyResult("a", r, 400);
    a = box.takeBatch("a", 500, 1);
    box.failBatch("a", "offline", 500);
    a = box.takeBatch("a", 5000, 1);   // in flight when saved
    box.setActive("b", false);
    Batch none = box.takeBatch("b", 500);
    CHECK(none.empty());

    const json saved = box.toJson();
    Outbox back(fast());
    CHECK(back.fromJson(json::parse(saved.dump())));
    CHECK(back.size() == 3 && back.nextSeq() == 4);
    CHECK(back.events()[1].id == box.events()[1].id);
    CHECK(back.events()[0].payload->value()["tracks"][0]["title"] == "Song \"quoted\" ü");
    CHECK(back.state("a", 1) == State::Acked);
    CHECK(back.state("a", 2) == State::RetryScheduled);   // was in flight: due again at once
    CHECK(*back.nextDueMs("a", 5001) == 5001);
    CHECK(back.counts("a").pending == 1);
    CHECK(!back.active("b"));
    CHECK(back.mappings("a")->at("track\nyt:abc").at("acme") == "TR-9");
    CHECK(back.lastError("a") == "offline");
    a = back.takeBatch("a", 5001);
    CHECK(a.events.size() == 2 && a.events[0].seq == 2);
    // New events continue the sequence.
    back.append(libsync::likes(false, {&t}), 6000);
    CHECK(back.events().back().seq == 4);

    // Not an outbox: empty, false.
    Outbox bad(fast());
    CHECK(!bad.fromJson(json{{"version", 2}}));
    CHECK(!bad.fromJson(json::array()));
    CHECK(!bad.fromJson(json{{"version", 1}, {"events", json::array({{{"seq", 2}}})}, {"plugins", json::object()}}));
    CHECK(bad.size() == 0 && !bad.wanted() && bad.nextSeq() == 1);

    // load(): JSON that is not an outbox goes aside as .corrupt and the previous save (.old) comes back with its
    // mappings.
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("st-syncoutbox-" + Outbox::newEventId());
    fs::create_directories(dir);
    const fs::path file = dir / "sync-outbox.json";
    CHECK(safefile::write(file, saved.dump()));
    CHECK(safefile::write(file, R"({"version": 1, "events": "broken", "plugins": {}})"));   // the good one is .old
    Outbox loaded(fast());
    CHECK(loaded.load(file));
    CHECK(loaded.size() == 3 && loaded.mappings("a")->at("track\nyt:abc").at("acme") == "TR-9");
    CHECK(fs::exists(dir / "sync-outbox.json.corrupt"));
    // Nothing usable at all: empty, false.
    const fs::path useless = dir / "useless.json";
    CHECK(safefile::write(useless, "[1, 2]", {.keepOld = false}));
    Outbox empty(fast());
    CHECK(!empty.load(useless) && empty.size() == 0 && empty.nextSeq() == 1);
    std::error_code ec;
    fs::remove_all(dir, ec);
}

static void testResult() {
    std::printf("result\n");
    std::string err;
    auto r = DeliveryResult::fromJson(json::parse(R"({
        "acked": ["a"],
        "retry": [{"id": "b", "reason": "429", "retry_after_ms": 5000}, {"id": "c"}],
        "failed": [{"id": "d", "reason": "gone"}],
        "external_id_updates": [{"entity": "track", "local_id": "yt:x", "provider": "acme", "external_id": "T1"}]
    })"), &err);
    CHECK(r.has_value());
    CHECK(r->acked == std::vector<std::string>{"a"});
    CHECK(r->retry.size() == 2 && r->retry[0].retryAfterMs == 5000 && !r->retry[1].retryAfterMs);
    CHECK(r->failed.size() == 1 && r->failed[0].reason == "gone");
    CHECK(r->idUpdates.size() == 1 && r->idUpdates[0].externalId == "T1");
    CHECK(DeliveryResult::fromJson(json::object()).has_value());   // nothing acked: all retried by the outbox
    CHECK(!DeliveryResult::fromJson(json::array(), &err) && !err.empty());
    CHECK(!DeliveryResult::fromJson(json{{"acked", "a"}}));
    CHECK(!DeliveryResult::fromJson(json{{"acked", {1}}}));
    CHECK(!DeliveryResult::fromJson(json{{"retry", {{{"reason", "x"}}}}}));
    CHECK(!DeliveryResult::fromJson(json{{"external_id_updates", {{{"entity", "album"}, {"local_id", "x"}, {"provider", "p"}}}}}));
}

static void testPerf() {
    std::printf("perf\n");
    Outbox box;
    box.addPlugin("p");
    std::vector<catalog::Track> songs;
    for (int i = 0; i < 5000; ++i) songs.push_back(song("yt:v" + std::to_string(i), "Song " + std::to_string(i)));
    std::vector<std::pair<int, const catalog::Track*>> items;
    for (int i = 0; i < 5000; ++i) items.emplace_back(i, &songs[i]);
    const auto t0 = std::chrono::steady_clock::now();
    box.append(itemsAdded(list("local:1", "Big"), items), 0);   // what the UI thread pays: the copies
    const auto t1 = std::chrono::steady_clock::now();
    const json saved = box.toJson();
    const auto t2 = std::chrono::steady_clock::now();
    CHECK(box.size() == 50);
    CHECK(saved["events"].size() == 50);
    const auto ms = [](auto a, auto b) { return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count(); };
    std::printf("  5000 songs: record %lld ms, JSON %lld ms (%zu bytes)\n", static_cast<long long>(ms(t0, t1)),
                static_cast<long long>(ms(t1, t2)), saved.dump().size());
    CHECK(ms(t0, t1) < 500);
}

int main() {
    SetConsoleOutputCP(CP_UTF8);
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    testPayload();
    testThrottled();
    testQueue();
    testBackoff();
    testPlugins();
    testMappings();
    testCompaction();
    testFile();
    testResult();
    testPerf();
    if (g_failures) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("all checks passed\n");
    return 0;
}
