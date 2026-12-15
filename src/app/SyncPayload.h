#pragma once
// What the library sync outbox records for a change of the local library (docs/DEVELOPMENT.md 3.98): the event type and
// its payload, enough for an external plugin to match the songs and lists without asking ShadeTube's database again.
//
// A record is made on the UI thread from copies of the songs and lists (app::Library calls these from its mutations);
// its JSON is built later, once, on whichever thread first needs it (the outbox's save on a worker, a delivery), so a
// change of thousands of songs costs the UI thread only the copy. Standalone (catalog models + nlohmann/json), tested
// by tests/syncoutbox.
//
// Payloads (fields the library does not know are null; ISRC is in none of ShadeTube's models, so "isrc" is always null):
//   track.like / track.unlike    {"tracks": [track...]}
//   playlist.create              {"playlist": playlist}
//   playlist.rename              {"playlist": playlist, "previous_name": "..."}
//   playlist.update              {"playlist": playlist, "previous_description": "..." | null}   (the description)
//   playlist.delete              {"playlist": playlist}
//   playlist.add_items           {"playlist": playlist, "tracks": [track + "position"...]}       (index after the add)
//   playlist.remove_items        {"playlist": playlist, "tracks": [track + "position"...]}       (index before the removal)
//   playlist.reorder             {"playlist": playlist, "tracks": [track...]}                     (the whole new order)
//   track    = {"local_id", "title", "artists": [names], "album", "duration_ms", "isrc",
//               "external_ids": {"ytm", "musicbrainz", "source_uri"}}
//   playlist = {"local_id", "name", "description", "external_ids": {}}
// external_ids come from the song's own id (a YouTube video, a MusicBrainz recording, source_uri: the
// "<service>:track:<id>" URI kept from an import from another service: only the string, nothing is asked of any service); a plugin's own ids (its external_id_updates) are
// added per plugin when its batch is built (app/SyncOutbox). Songs of local files have "local:<hash of the path>" ids:
// the path itself never leaves the app.
#include "catalog/Models.h"

#include <nlohmann/json.hpp>

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace st::app::libsync {

// An event's payload: ready JSON (read back from the outbox's file) or built from copies on first use. Immutable once
// built; value() is safe from any thread.
class Payload {
public:
    explicit Payload(nlohmann::json json);
    explicit Payload(std::function<nlohmann::json()> build);
    const nlohmann::json& value() const;

private:
    mutable std::once_flag once_;
    mutable nlohmann::json json_;
    mutable std::function<nlohmann::json()> build_;
};

struct Record {
    std::string type;                         // "track.like", "playlist.add_items", ...
    std::shared_ptr<const Payload> payload;
};

// At most this many songs in one event: a big import becomes several events (and several plugin batches).
inline constexpr size_t kMaxTracksPerEvent = 100;

// The JSON of one song / one list (see above).
nlohmann::json trackJson(const catalog::Track& t);
nlohmann::json playlistJson(const catalog::Playlist& p);
// A song's ids from other services, from its own id and cached video: {"ytm", "musicbrainz", "source_uri"} (null
// when unknown).
nlohmann::json trackExternalIds(const catalog::Track& t);

// `t` with what it lacks (title, artists, album, length, video) taken from other copies of the same song (same id): a
// like can come from a place that only had the song's id (a deep link, a notification, a list being loaded), and the
// plugin needs the name to find the song. The first copy that has a field gives it; `t`'s own fields stay.
catalog::Track completeTrack(const catalog::Track& t, const std::vector<const catalog::Track*>& copies);
// Whether a song has what a plugin matches by: a title and at least one artist name.
bool hasNames(const catalog::Track& t);

// The records of one change. Songs are copied (the caller's vectors may change right after).
std::vector<Record> likes(bool liked, const std::vector<const catalog::Track*>& tracks);
Record playlistCreated(const catalog::Playlist& p);
Record playlistRenamed(const catalog::Playlist& p, const std::string& previousName);
Record playlistUpdated(const catalog::Playlist& p, const std::string& previousDescription);
Record playlistDeleted(const catalog::Playlist& p);
// (position, song) pairs, in the order the songs should be applied.
std::vector<Record> itemsAdded(const catalog::Playlist& p, const std::vector<std::pair<int, const catalog::Track*>>& tracks);
std::vector<Record> itemsRemoved(const catalog::Playlist& p, const std::vector<std::pair<int, const catalog::Track*>>& tracks);
Record reordered(const catalog::Playlist& p, const std::vector<catalog::Track>& tracks);

} // namespace st::app::libsync
