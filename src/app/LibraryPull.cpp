#include "app/LibraryPull.h"

#include "core/Utf.h"

#include <algorithm>
#include <cwctype>
#include <unordered_set>

namespace st::app::libpull {

using catalog::Track;
using nlohmann::json;

namespace {

constexpr size_t kMaxText = 1000;
constexpr size_t kMaxId = 512;
constexpr size_t kMaxArtists = 20;

std::string text(const json& j, const char* key, size_t max = kMaxText) {
    const auto it = j.find(key);
    if (it == j.end()) return {};
    std::string s;
    if (it->is_string()) s = it->get<std::string>();
    else if (it->is_number_integer()) s = std::to_string(it->get<long long>());
    else return {};
    if (s.size() > max) {
        s.resize(max);
        while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0xC0) == 0x80) s.pop_back();   // a cut UTF-8 char
        if (!s.empty() && (static_cast<unsigned char>(s.back()) & 0x80)) s.pop_back();
    }
    return s;
}

int64_t number(const json& j, const char* key) {
    const auto it = j.find(key);
    if (it == j.end() || !it->is_number()) return 0;
    const double v = it->get<double>();
    return v > 0 && v < 9.2e18 ? static_cast<int64_t>(v) : 0;
}

std::optional<PullTrack> track(const json& j) {
    if (!j.is_object()) return std::nullopt;
    PullTrack t;
    t.provider = text(j, "provider", 64);
    t.externalId = text(j, "external_id", kMaxId);
    t.title = text(j, "title");
    if (t.provider.empty() || t.externalId.empty() || t.title.empty()) return std::nullopt;
    if (const auto a = j.find("artists"); a != j.end()) {
        if (a->is_string()) {
            if (!a->get<std::string>().empty()) t.artists.push_back(a->get<std::string>().substr(0, kMaxText));
        } else if (a->is_array()) {
            for (const auto& x : *a) {
                if (t.artists.size() >= kMaxArtists) break;
                if (x.is_string() && !x.get<std::string>().empty()) t.artists.push_back(x.get<std::string>().substr(0, kMaxText));
                else if (x.is_object() && x.contains("name") && x["name"].is_string()) t.artists.push_back(x["name"].get<std::string>().substr(0, kMaxText));
            }
        }
    }
    t.album = text(j, "album");
    t.durationMs = static_cast<int>(std::min<int64_t>(number(j, "duration_ms"), 24 * 3600 * 1000));
    t.addedAtMs = number(j, "added_at_ms");
    return t;
}


} // namespace

Totals& Totals::operator+=(const Totals& o) {
    liked += o.liked;
    playlistsNew += o.playlistsNew;
    playlistsUpdated += o.playlistsUpdated;
    playlistSongs += o.playlistSongs;
    skipped += o.skipped;
    return *this;
}

std::optional<Page> parsePage(const json& j, std::string* why) {
    auto fail = [&](const char* w) -> std::optional<Page> {
        if (why) *why = w;
        return std::nullopt;
    };
    if (!j.is_object()) return fail("pullLibrary must return an object");
    Page page;
    size_t songs = 0;
    if (const auto l = j.find("liked"); l != j.end() && !l->is_null()) {
        if (!l->is_array()) return fail("liked must be an array");
        for (const auto& x : *l) {
            if (++songs > kMaxTracksPerPage) return fail("too many songs on one page (at most 20000)");
            if (auto t = track(x)) page.liked.push_back(std::move(*t));
            else ++page.skipped;
        }
    }
    if (const auto ps = j.find("playlists"); ps != j.end() && !ps->is_null()) {
        if (!ps->is_array()) return fail("playlists must be an array");
        if (ps->size() > kMaxPlaylistsPerPage) return fail("too many playlists on one page (at most 2000)");
        for (const auto& x : *ps) {
            if (!x.is_object()) {
                ++page.skipped;
                continue;
            }
            PullPlaylist p;
            p.provider = text(x, "provider", 64);
            p.externalId = text(x, "external_id", kMaxId);
            p.name = text(x, "name");
            p.description = text(x, "description", 4000);
            if (p.provider.empty() || p.externalId.empty()) {
                ++page.skipped;
                continue;
            }
            if (const auto ts = x.find("tracks"); ts != x.end() && !ts->is_null()) {
                if (!ts->is_array()) return fail("a playlist's tracks must be an array");
                for (const auto& y : *ts) {
                    if (++songs > kMaxTracksPerPage) return fail("too many songs on one page (at most 20000)");
                    if (auto t = track(y)) p.tracks.push_back(std::move(*t));
                    else ++page.skipped;
                }
            }
            page.playlists.push_back(std::move(p));
        }
    }
    if (const auto c = j.find("next_cursor"); c != j.end() && !c->is_null()) {
        if (!c->is_string()) return fail("next_cursor must be a string or null");
        if (!c->get<std::string>().empty()) {
            if (c->get<std::string>().size() > 64 * 1024) return fail("next_cursor is too long");
            page.nextCursor = c->get<std::string>();
        }
    }
    if (const auto pr = j.find("progress"); pr != j.end() && pr->is_object()) {
        if (const auto d = pr->find("done"); d != pr->end() && d->is_number()) page.progress.done = std::max<int64_t>(0, d->get<int64_t>());
        if (const auto t = pr->find("total"); t != pr->end() && t->is_number()) page.progress.total = std::max<int64_t>(0, t->get<int64_t>());
        page.progress.label = text(*pr, "label", 200);
    }
    return page;
}

std::string nameKey(const std::string& title, const std::vector<std::string>& artists) {
    auto fold = [](const std::string& s) {
        std::wstring w = foldForSearch(toWide(s)), out;
        bool space = false;
        for (wchar_t c : w) {
            if (std::iswalnum(static_cast<wint_t>(c))) {
                if (space && !out.empty()) out += L' ';
                out += c;
                space = false;
            } else {
                space = true;
            }
        }
        return toUtf8(out);
    };
    std::vector<std::string> names;
    for (const auto& a : artists)
        if (auto f = fold(a); !f.empty()) names.push_back(std::move(f));
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    std::string key = fold(title);
    if (key.empty()) return {};
    key += '\t';
    for (size_t i = 0; i < names.size(); ++i) key += (i ? "," : "") + names[i];
    return key;
}

std::string nameKey(const Track& t) {
    std::vector<std::string> artists;
    for (const auto& a : t.artists) artists.push_back(a.name);
    return nameKey(t.name, artists);
}

Importer::Importer(const Target& library, const libsync::Mappings& mappings) : library_(&library) {
    for (const auto& [key, providers] : mappings) {
        const size_t nl = key.find('\n');
        if (nl == std::string::npos) continue;
        const std::string entity = key.substr(0, nl), localId = key.substr(nl + 1);
        if (entity != "track" && entity != "playlist") continue;
        auto& into = entity == "track" ? trackIds_ : playlistIds_;
        for (const auto& [provider, external] : providers) into[provider + '\n' + external] = localId;
    }
    index(library);
}

void Importer::index(const Target& library) {
    byId_.clear();
    likedByName_.clear();
    for (const auto& t : library.liked()) {
        byId_.emplace(t.id, &t);
        if (auto k = nameKey(t); !k.empty()) likedByName_.emplace(std::move(k), &t);
    }
    // Songs of the plugin's lists, by the id its mapping names (a song added to a list but never liked).
    for (const auto& [key, localList] : playlistIds_) {
        if (const auto* tracks = library.playlistTracks(localList))
            for (const auto& t : *tracks) byId_.emplace(t.id, &t);
    }
}

const Track* Importer::local(const PullTrack& t, const std::vector<Track>* list) const {
    if (const auto m = trackIds_.find(t.key()); m != trackIds_.end()) {
        if (const auto it = byId_.find(m->second); it != byId_.end()) return it->second;
        if (list)
            for (const auto& x : *list)
                if (x.id == m->second) return &x;
    }
    const std::string name = nameKey(t.title, t.artists);
    if (name.empty()) return nullptr;
    if (list)
        for (const auto& x : *list)
            if (nameKey(x) == name) return &x;
    if (const auto it = likedByName_.find(name); it != likedByName_.end()) return it->second;
    return nullptr;
}

std::vector<PullTrack> Importer::wanted(const Page& page) const {
    std::vector<PullTrack> out;
    std::unordered_set<std::string> seen;
    auto want = [&](const PullTrack& t, const std::vector<Track>* list) {
        if (!seen.insert(t.key()).second) return;
        if (!local(t, list)) out.push_back(t);
    };
    for (const auto& t : page.liked) want(t, nullptr);
    for (const auto& p : page.playlists) {
        const std::vector<Track>* list = nullptr;
        if (const auto it = playlistIds_.find(p.provider + '\n' + p.externalId); it != playlistIds_.end())
            list = library_->playlistTracks(it->second);
        for (const auto& t : p.tracks) want(t, list);
    }
    return out;
}

Totals Importer::apply(const Page& page, const std::unordered_map<std::string, Track>& matched, Target& library,
                       std::vector<libsync::DeliveryResult::IdUpdate>& ids) {
    Totals totals;
    totals.skipped = page.skipped;
    index(library);
    std::unordered_set<std::string> mapped;
    auto map = [&](const std::string& entity, const std::string& localId, const std::string& provider, const std::string& external) {
        if (localId.empty() || !mapped.insert(entity + '\n' + localId + '\n' + provider + '\n' + external).second) return;
        ids.push_back({entity, localId, provider, external});
        (entity == "track" ? trackIds_ : playlistIds_)[provider + '\n' + external] = localId;
    };
    // The song a pulled one becomes: a local copy, else the match.
    auto resolve = [&](const PullTrack& t, const std::vector<Track>* list) -> std::optional<Track> {
        if (const Track* l = local(t, list)) return *l;
        if (const auto m = matched.find(t.key()); m != matched.end() && !m->second.id.empty()) return m->second;
        return std::nullopt;
    };

    std::vector<Track> toLike;
    std::unordered_set<std::string> liking;
    for (const auto& t : page.liked) {
        auto song = resolve(t, nullptr);
        if (!song) {
            ++totals.skipped;
            continue;
        }
        map("track", song->id, t.provider, t.externalId);
        if (library.isLiked(song->id) || !liking.insert(song->id).second) continue;
        if (t.addedAtMs > 0) song->addedAt = t.addedAtMs / 1000;
        toLike.push_back(std::move(*song));
    }
    totals.liked = toLike.empty() ? 0 : library.likeAll(toLike);
    index(library);   // the liked songs moved

    for (const auto& p : page.playlists) {
        const std::string key = p.provider + '\n' + p.externalId;
        std::string id;
        if (const auto it = playlistIds_.find(key); it != playlistIds_.end() && library.hasPlaylist(it->second)) id = it->second;
        bool fresh = false;
        if (id.empty()) {
            id = library.createPlaylist(p.name, p.description);
            if (id.empty()) continue;
            fresh = true;
            ++totals.playlistsNew;
        }
        map("playlist", id, p.provider, p.externalId);
        const std::vector<Track>* have = library.playlistTracks(id);
        std::vector<Track> songs;
        std::unordered_set<std::string> inList;
        if (have)
            for (const auto& x : *have) inList.insert(x.id);
        for (const auto& t : p.tracks) {
            auto song = resolve(t, have);
            if (!song) {
                ++totals.skipped;
                continue;
            }
            map("track", song->id, t.provider, t.externalId);
            if (!inList.insert(song->id).second) continue;   // the list has it (or this page named it twice)
            songs.push_back(std::move(*song));
        }
        const int added = songs.empty() ? 0 : library.addToPlaylist(id, songs);
        totals.playlistSongs += added;
        if (added > 0 && !fresh) ++totals.playlistsUpdated;
    }
    return totals;
}

Totals writePage(const Page& page, const std::unordered_map<std::string, Track>& matched, Target& library,
                 libsync::Outbox& outbox, const std::string& pluginId) {
    std::vector<libsync::DeliveryResult::IdUpdate> ids;
    Totals totals;
    {
        const PausedSync quiet(library);
        const auto mappings = outbox.mappings(pluginId);
        Importer importer(library, *mappings);
        totals = importer.apply(page, matched, library, ids);
    }
    outbox.addMappings(pluginId, ids);
    return totals;
}

Outcome run(const Run& r) {
    Outcome out;
    std::optional<std::string> cursor;
    for (;;) {
        if (r.cancelled && r.cancelled()) {
            out.cancelled = true;
            return out;
        }
        if (out.pages >= kMaxPages) {
            out.capped = true;
            return out;
        }
        json result;
        try {
            result = r.call(json{{"cursor", cursor ? json(*cursor) : json(nullptr)}});
        } catch (const std::exception& e) {
            if (r.cancelled && r.cancelled()) out.cancelled = true;
            else out.error = e.what();
            return out;
        }
        ++out.pages;
        std::string why;
        auto page = parsePage(result, &why);
        if (!page) {
            out.error = "pullLibrary returned something that is not a PullResult: " + why;
            return out;
        }
        if (r.onPage) r.onPage(*page, out.pages);
        if (r.write) {
            try {
                out.totals += r.write(*page);
            } catch (const std::exception& e) {   // the matching was cancelled, the network went
                if (r.cancelled && r.cancelled()) out.cancelled = true;
                else out.error = e.what();
                return out;
            }
        }
        if (!page->nextCursor) {
            out.finished = true;
            return out;
        }
        if (cursor && *cursor == *page->nextCursor) {
            out.error = "pullLibrary returned the same next_cursor again";
            return out;
        }
        cursor = std::move(page->nextCursor);
    }
}

} // namespace st::app::libpull
