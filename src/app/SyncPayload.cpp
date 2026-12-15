#include "app/SyncPayload.h"

#include <algorithm>
#include <cctype>
#include <string_view>

namespace st::app::libsync {

using catalog::Playlist;
using catalog::Track;
using nlohmann::json;

Payload::Payload(nlohmann::json j) : json_(std::move(j)) {}

Payload::Payload(std::function<nlohmann::json()> build) : build_(std::move(build)) {}

const nlohmann::json& Payload::value() const {
    std::call_once(once_, [this] {
        if (build_) {
            json_ = build_();
            build_ = nullptr;   // the copies it holds go with it
        }
    });
    return json_;
}

namespace {

// 8-4-4-4-12 hex digits (a MusicBrainz id).
bool isMbid(std::string_view s) {
    if (s.size() != 36) return false;
    for (size_t i = 0; i < s.size(); ++i) {
        const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? s[i] != '-' : !std::isxdigit(static_cast<unsigned char>(s[i]))) return false;
    }
    return true;
}

json stringOrNull(const std::string& s) { return s.empty() ? json(nullptr) : json(s); }

json tracksJson(const std::vector<std::pair<int, Track>>& tracks, bool withPosition) {
    json list = json::array();
    for (const auto& [position, t] : tracks) {
        json j = trackJson(t);
        if (withPosition) j["position"] = position;
        list.push_back(std::move(j));
    }
    return list;
}

// Positioned songs, cut into events of at most kMaxTracksPerEvent.
std::vector<Record> chunked(const std::string& type, const Playlist* playlist,
                            const std::vector<std::pair<int, const Track*>>& tracks, bool withPosition) {
    std::vector<Record> out;
    for (size_t at = 0; at < tracks.size(); at += kMaxTracksPerEvent) {
        auto part = std::make_shared<std::vector<std::pair<int, Track>>>();
        const size_t end = std::min(tracks.size(), at + kMaxTracksPerEvent);
        part->reserve(end - at);
        for (size_t i = at; i < end; ++i) part->emplace_back(tracks[i].first, *tracks[i].second);
        std::shared_ptr<const Playlist> list = playlist ? std::make_shared<Playlist>(*playlist) : nullptr;
        out.push_back({type, std::make_shared<Payload>([part, list, withPosition] {
                           json j = json::object();
                           if (list) j["playlist"] = playlistJson(*list);
                           j["tracks"] = tracksJson(*part, withPosition);
                           return j;
                       })});
    }
    return out;
}

// "<service>:track:<id>": the URI a song imported from another service keeps as its id (a letters-only scheme, the
// literal "track", a non-empty id without spaces).
bool isSourceUri(const std::string& id) {
    const size_t colon = id.find(':');
    if (colon == 0 || colon == std::string::npos || id.compare(colon, 7, ":track:") != 0 || id.size() <= colon + 7)
        return false;
    for (size_t i = 0; i < colon; ++i)
        if (!std::isalpha(static_cast<unsigned char>(id[i]))) return false;
    for (size_t i = colon + 7; i < id.size(); ++i)
        if (std::isspace(static_cast<unsigned char>(id[i])) || id[i] == ':') return false;
    return true;
}

} // namespace

json trackExternalIds(const Track& t) {
    std::string ytm = t.videoId;
    if (ytm.empty() && t.id.rfind("yt:", 0) == 0) ytm = t.id.substr(3);
    return json{
        {"ytm", stringOrNull(ytm)},
        {"musicbrainz", isMbid(t.id) ? json(t.id) : json(nullptr)},
        {"source_uri", isSourceUri(t.id) ? json(t.id) : json(nullptr)},
    };
}

json trackJson(const Track& t) {
    json artists = json::array();
    for (const auto& a : t.artists)
        if (!a.name.empty()) artists.push_back(a.name);
    return json{
        {"local_id", t.id},
        {"title", stringOrNull(t.name)},
        {"artists", std::move(artists)},
        {"album", stringOrNull(t.album.name)},
        {"duration_ms", t.durationMs > 0 ? json(t.durationMs) : json(nullptr)},
        {"isrc", nullptr},
        {"external_ids", trackExternalIds(t)},
    };
}

json playlistJson(const Playlist& p) {
    return json{
        {"local_id", p.id},
        {"name", p.name},
        {"description", stringOrNull(p.description)},
        {"external_ids", json::object()},
    };
}

bool hasNames(const Track& t) {
    if (t.name.empty()) return false;
    return std::any_of(t.artists.begin(), t.artists.end(), [](const catalog::ArtistRef& a) { return !a.name.empty(); });
}

Track completeTrack(const Track& t, const std::vector<const Track*>& copies) {
    Track out = t;
    for (const Track* c : copies) {
        if (!c || c == &t || c->id != t.id) continue;
        if (out.name.empty()) out.name = c->name;
        const bool namedArtists =
            std::any_of(out.artists.begin(), out.artists.end(), [](const catalog::ArtistRef& a) { return !a.name.empty(); });
        if (!namedArtists && !c->artists.empty()) out.artists = c->artists;
        if (out.album.name.empty() && !c->album.name.empty()) {
            out.album.name = c->album.name;
            if (out.album.id.empty()) out.album.id = c->album.id;
        }
        if (out.album.images.empty()) out.album.images = c->album.images;
        if (out.durationMs <= 0) out.durationMs = c->durationMs;
        if (out.videoId.empty()) out.videoId = c->videoId;
        if (hasNames(out) && !out.album.name.empty() && out.durationMs > 0 && !out.videoId.empty()) break;
    }
    return out;
}

std::vector<Record> likes(bool liked, const std::vector<const Track*>& tracks) {
    std::vector<std::pair<int, const Track*>> list;
    list.reserve(tracks.size());
    for (const Track* t : tracks) list.emplace_back(0, t);
    return chunked(liked ? "track.like" : "track.unlike", nullptr, list, false);
}

Record playlistCreated(const Playlist& p) {
    return {"playlist.create", std::make_shared<Payload>(json{{"playlist", playlistJson(p)}})};
}

Record playlistRenamed(const Playlist& p, const std::string& previousName) {
    return {"playlist.rename",
            std::make_shared<Payload>(json{{"playlist", playlistJson(p)}, {"previous_name", previousName}})};
}

Record playlistUpdated(const Playlist& p, const std::string& previousDescription) {
    return {"playlist.update", std::make_shared<Payload>(
                                   json{{"playlist", playlistJson(p)}, {"previous_description", stringOrNull(previousDescription)}})};
}

Record playlistDeleted(const Playlist& p) {
    return {"playlist.delete", std::make_shared<Payload>(json{{"playlist", playlistJson(p)}})};
}

std::vector<Record> itemsAdded(const Playlist& p, const std::vector<std::pair<int, const Track*>>& tracks) {
    return chunked("playlist.add_items", &p, tracks, true);
}

std::vector<Record> itemsRemoved(const Playlist& p, const std::vector<std::pair<int, const Track*>>& tracks) {
    // Each event's positions are in the list as it stands before that event: the songs of the events before it are
    // already gone (a plugin applies the events one after another).
    std::vector<std::pair<int, const Track*>> ordered(tracks);
    std::stable_sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (size_t i = 0; i < ordered.size(); ++i)
        ordered[i].first -= static_cast<int>(i / kMaxTracksPerEvent * kMaxTracksPerEvent);
    return chunked("playlist.remove_items", &p, ordered, true);
}

Record reordered(const Playlist& p, const std::vector<Track>& tracks) {
    auto list = std::make_shared<Playlist>(p);
    auto songs = std::make_shared<std::vector<Track>>(tracks);
    return {"playlist.reorder", std::make_shared<Payload>([list, songs] {
                json arr = json::array();
                for (const auto& t : *songs) arr.push_back(trackJson(t));
                return json{{"playlist", playlistJson(*list)}, {"tracks", std::move(arr)}};
            })};
}

} // namespace st::app::libsync
