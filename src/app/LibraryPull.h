#pragma once
// A sync plugin's library brought into ShadeTube (docs/DEVELOPMENT.md 3.99, capability "library.pull"): the pages its
// pullLibrary({cursor}) returns, read (parsePage) and written into the local library (Importer) without anything going
// back out through the sync outbox.
//
// The plugin's page (PullResult):
//   {"liked": [PullTrack...], "playlists": [PullPlaylist...], "next_cursor": "..." | null,
//    "progress": {"done": 2, "total": 10, "label": "..."}}
//   PullTrack    = {"provider", "external_id", "title", "artists": [names], "album", "duration_ms", "added_at_ms"}
//   PullPlaylist = {"provider", "external_id", "name", "description", "tracks": [PullTrack...]}
// A list's songs may come over several pages (the same provider + external_id): they go into the same local list.
//
// Writing a page (UI thread):
//   1. Importer::wanted() — the songs no local copy stands for yet; only those are matched in the active catalog (the
//      same matching as the library import from other services, app/CatalogMatch: a song no result fits stays a song known by
//      its name and is found on YouTube when it plays).
//   2. Importer::apply() (writePage(): with the library's sync paused, app::Library::pauseSync) — liked songs not liked yet are liked; each list is found by the plugin's id kept in the outbox
//      (its mappings), else made and mapped; a list only gets the songs it lacks (nothing local is removed). The ids of
//      every song and list are returned as mappings for the plugin, so its later events name them by its own ids.
// A song stands for a pulled one when the plugin's mapping names it, else when its title and artists are the same
// (case, accents and punctuation aside) as a liked song's or a song's of that list.
//
// Standalone (catalog models + nlohmann/json + app/SyncOutbox's mapping types): tests/syncoutbox compiles it with a
// library of its own (Target).
#include "app/SyncOutbox.h"
#include "catalog/Models.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace st::app::libpull {

inline constexpr int kMaxPages = 500;                  // pullLibrary calls of one run, whatever next_cursor says
inline constexpr size_t kMaxTracksPerPage = 20000;     // songs on one page (liked + every list's)
inline constexpr size_t kMaxPlaylistsPerPage = 2000;

struct PullTrack {
    std::string provider;
    std::string externalId;
    std::string title;
    std::vector<std::string> artists;
    std::string album;
    int durationMs = 0;
    int64_t addedAtMs = 0;
    std::string key() const { return provider + '\n' + externalId; }
};

struct PullPlaylist {
    std::string provider;
    std::string externalId;
    std::string name;
    std::string description;
    std::vector<PullTrack> tracks;
};

struct Progress {
    int64_t done = -1, total = -1;   // -1 = not given
    std::string label;
};

struct Page {
    std::vector<PullTrack> liked;
    std::vector<PullPlaylist> playlists;
    std::optional<std::string> nextCursor;   // nullopt = the last page
    Progress progress;
    int skipped = 0;                         // rows without an id or a title
};

// The plugin's answer -> a page; nullopt (and `why`) when it is not a PullResult. Rows without provider, external_id
// or title are skipped (counted); text is cut to sane lengths.
std::optional<Page> parsePage(const nlohmann::json& j, std::string* why = nullptr);

// The words a song is compared by: title and artists folded (case, accents, punctuation), the artists in any order.
std::string nameKey(const std::string& title, const std::vector<std::string>& artists);
std::string nameKey(const catalog::Track& t);

// The library as a pull sees and changes it: app::Library in the app (with its sync paused), a fake in tests.
class Target {
public:
    virtual ~Target() = default;
    virtual const std::vector<catalog::Track>& liked() const = 0;
    virtual bool isLiked(const std::string& trackId) const = 0;
    virtual bool hasPlaylist(const std::string& id) const = 0;
    virtual const std::vector<catalog::Track>* playlistTracks(const std::string& id) const = 0;
    virtual int likeAll(const std::vector<catalog::Track>& tracks) = 0;
    virtual std::string createPlaylist(const std::string& name, const std::string& description) = 0;
    virtual int addToPlaylist(const std::string& id, const std::vector<catalog::Track>& tracks) = 0;
    // Whether the library's changes are recorded for the sync plugins (app::Library::pauseSync): off while a page is
    // written, so nothing of it goes back out.
    virtual void pauseSync(bool paused) = 0;
};

// pauseSync(true) for its lifetime.
class PausedSync {
public:
    explicit PausedSync(Target& t) : t_(t) { t_.pauseSync(true); }
    ~PausedSync() { t_.pauseSync(false); }
    PausedSync(const PausedSync&) = delete;
    PausedSync& operator=(const PausedSync&) = delete;

private:
    Target& t_;
};

struct Totals {
    int liked = 0;            // songs liked
    int playlistsNew = 0;     // lists made
    int playlistsUpdated = 0; // lists that got songs
    int playlistSongs = 0;    // songs added to lists
    int skipped = 0;
    Totals& operator+=(const Totals& o);
};

class Importer {
public:
    // `mappings`: the plugin's ids as the outbox keeps them ("<entity>\n<local_id>" -> provider -> id).
    Importer(const Target& library, const libsync::Mappings& mappings);

    // The page's songs (one per provider + id) that nothing local stands for: the ones to match. The library given to
    // the constructor must still be there.
    std::vector<PullTrack> wanted(const Page& page) const;

    // Writes the page. `matched`: PullTrack::key() -> the catalog's song (or the song known by name) for the wanted
    // ones; a song with neither a local copy nor a match is left out. `ids` gets the mappings to keep for the plugin.
    Totals apply(const Page& page, const std::unordered_map<std::string, catalog::Track>& matched, Target& library,
                 std::vector<libsync::DeliveryResult::IdUpdate>& ids);

private:
    const catalog::Track* local(const PullTrack& t, const std::vector<catalog::Track>* list) const;
    void index(const Target& library);

    const Target* library_ = nullptr;
    std::unordered_map<std::string, std::string> trackIds_;      // provider \n external id -> local song id
    std::unordered_map<std::string, std::string> playlistIds_;   // provider \n external id -> local list id
    std::unordered_map<std::string, const catalog::Track*> byId_;
    std::unordered_map<std::string, const catalog::Track*> likedByName_;
};


// Writes one page with the sync paused and keeps the ids it named in the outbox for `pluginId`. `matched` as for
// Importer::apply (from the songs Importer::wanted gave).
Totals writePage(const Page& page, const std::unordered_map<std::string, catalog::Track>& matched, Target& library,
                 libsync::Outbox& outbox, const std::string& pluginId);

// A whole pull: pullLibrary({"cursor": null}), then {"cursor": next_cursor} until it is null, at most kMaxPages calls;
// a cursor that comes back unchanged ends it (a plugin that would loop for ever). Each page goes to `write` (the app:
// matching on the calling thread, writing on the UI thread) and to `onPage` first (progress).
struct Run {
    std::function<nlohmann::json(const nlohmann::json& options)> call;   // throws: the run ends with its message
    std::function<Totals(const Page& page)> write;
    std::function<bool()> cancelled;                                      // checked between pages
    std::function<void(const Page& page, int pageNumber)> onPage;
};
struct Outcome {
    Totals totals;
    int pages = 0;
    bool finished = false;    // the last page came (next_cursor null)
    bool cancelled = false;
    bool capped = false;      // kMaxPages reached
    std::string error;        // the call threw, the page was not a PullResult or the cursor did not move
};
Outcome run(const Run& run);

} // namespace st::app::libpull
