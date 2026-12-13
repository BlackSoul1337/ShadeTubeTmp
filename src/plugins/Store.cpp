#include "plugins/Store.h"

#include "core/Crypto.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/SafeFile.h"
#include "core/Secret.h"
#include "plugins/Zip.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <fstream>
#include <functional>
#include <optional>
#include <set>
#include <system_error>

namespace st::plugins {

using nlohmann::json;
namespace fs = std::filesystem;

namespace {

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// A file of the package being installed: its path inside the package and how to read it.
struct SourceFile {
    std::string path;
    uint64_t size = 0;
    std::function<std::string()> read;
};

bool junk(std::string_view path) {
    return path.starts_with("__MACOSX/") || path == ".DS_Store" || path.ends_with("/.DS_Store") || path == "Thumbs.db" ||
           path.ends_with("/Thumbs.db");
}

std::vector<SourceFile> filesOfFolder(const fs::path& dir) {
    std::vector<SourceFile> out;
    std::error_code ec;
    fs::recursive_directory_iterator it(dir, fs::directory_options::none, ec), end;
    if (ec) throw InstallError("cannot read the folder");
    for (; it != end; it.increment(ec)) {
        if (ec) throw InstallError("cannot read the folder");
        const fs::file_status link = it->symlink_status(ec);
        if (fs::is_symlink(link)) throw InstallError("the package holds a link: " + it->path().filename().string());
        if (fs::is_directory(link)) continue;
        if (!fs::is_regular_file(link)) throw InstallError("the package holds something that is not a file");
        const std::string rel = it->path().lexically_relative(dir).generic_string();
        if (junk(rel)) continue;
        if (!safeRelativePath(rel)) throw InstallError("a file name the package may not hold: " + rel);
        if (out.size() >= Store::kMaxFiles) throw InstallError("the package holds too many files");
        const fs::path file = it->path();
        const uint64_t size = fs::file_size(file, ec);
        if (ec) throw InstallError("cannot read " + rel);
        out.push_back({rel, size, [file, rel] {
                           std::ifstream f(file, std::ios::binary);
                           std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                           if (!f && !f.eof()) throw InstallError("cannot read " + rel);
                           return data;
                       }});
    }
    return out;
}

std::vector<SourceFile> filesOfZip(const fs::path& file) {
    std::vector<zip::Entry> entries;
    try {
        entries = zip::entries(file);
    } catch (const std::exception& e) {
        throw InstallError(e.what());
    }
    std::vector<SourceFile> out;
    for (const zip::Entry& e : entries) {
        if (e.directory() || junk(e.name)) continue;
        if (!safeRelativePath(e.name)) throw InstallError("a file name the package may not hold: " + e.name);
        if (out.size() >= Store::kMaxFiles) throw InstallError("the package holds too many files");
        out.push_back({e.name, e.size, [file, e] {
                           try {
                               return zip::read(file, e, Store::kMaxFileBytes);
                           } catch (const std::exception& x) {
                               throw InstallError(e.name + ": " + x.what());
                           }
                       }});
    }
    return out;
}

void writeFile(const fs::path& file, const std::string& data) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream f(file, std::ios::binary | std::ios::trunc);
    f.write(data.data(), static_cast<std::streamsize>(data.size()));
    f.close();
    if (!f) throw InstallError("cannot write the plugin's files");
}

std::string readText(const fs::path& file, uint64_t limit) {
    std::error_code ec;
    const uint64_t size = fs::file_size(file, ec);
    if (ec) throw InstallError("missing " + file.filename().string());
    if (size > limit) throw InstallError(file.filename().string() + " is too large");
    std::ifstream f(file, std::ios::binary);
    std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return data;
}

json freshState() { return {{"enabled", false}, {"installed_ms", nowMs()}, {"settings", json::object()}, {"secrets", json::object()}}; }

bool hasValue(const json& v) { return !v.is_null() && !(v.is_string() && v.get_ref<const std::string&>().empty()); }

} // namespace

Store::Store(fs::path root) : root_(std::move(root)) {}

fs::path Store::defaultRoot() { return paths::appData() / "plugins"; }

void Store::scan() {
    if (scanned_) return;
    scanned_ = true;
    std::error_code ec;
    for (fs::directory_iterator it(root_, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string id = it->path().filename().string();
        if (!validId(id) || plugins_.count(id)) continue;
        find(id);
    }
}

Store::Plugin* Store::find(const std::string& id) {
    if (const auto it = plugins_.find(id); it != plugins_.end()) return &it->second;
    if (!validId(id)) return nullptr;
    const fs::path dir = root_ / id;
    std::error_code ec;
    if (!fs::is_regular_file(dir / "package" / "manifest.json", ec)) return nullptr;
    Plugin p;
    try {
        p.info.manifest = parseManifest(readText(dir / "package" / "manifest.json", 1 << 20));
    } catch (const std::exception& e) {
        ST_LOG_WARN("plugins", "{}: skipped, its manifest no longer loads: {}", id, e.what());
        return nullptr;
    }
    if (p.info.manifest.id != id) {
        ST_LOG_WARN("plugins", "{}: skipped, its manifest names \"{}\"", id, p.info.manifest.id);
        return nullptr;
    }
    p.info.dir = dir;
    p.state = safefile::readJson(dir / "state.json").value_or(freshState());
    if (!p.state.contains("settings") || !p.state["settings"].is_object()) p.state["settings"] = json::object();
    if (!p.state.contains("secrets") || !p.state["secrets"].is_object()) p.state["secrets"] = json::object();
    p.info.enabled = p.state.value("enabled", false) == true;
    p.info.installedMs = p.state.value("installed_ms", int64_t{0});
    return &plugins_.emplace(id, std::move(p)).first->second;
}

Store::Plugin& Store::need(const std::string& id) {
    Plugin* p = find(id);
    if (!p) throw StorageError("no plugin \"" + id + "\"");
    return *p;
}

void Store::saveState(Plugin& p) {
    p.state["enabled"] = p.info.enabled;
    p.state["installed_ms"] = p.info.installedMs;
    if (!safefile::write(p.info.dir / "state.json", p.state.dump(2)))
        ST_LOG_WARN("plugins", "{}: state.json could not be saved", p.info.manifest.id);
}

Manifest Store::install(const fs::path& source) {
    std::error_code ec;
    std::vector<SourceFile> files;
    if (fs::is_directory(source, ec)) files = filesOfFolder(source);
    else if (fs::is_regular_file(source, ec)) files = filesOfZip(source);
    else throw InstallError("no such file or folder");

    // manifest.json at the top, or in the one folder everything is in (a zipped folder).
    std::string prefix;
    const auto has = [&](const std::string& path) {
        return std::any_of(files.begin(), files.end(), [&](const SourceFile& f) { return f.path == path; });
    };
    if (!has("manifest.json")) {
        const std::string first = files.empty() ? std::string() : files.front().path;
        const size_t slash = first.find('/');
        const std::string top = slash == std::string::npos ? std::string() : first.substr(0, slash + 1);
        const bool oneFolder = !top.empty() && std::all_of(files.begin(), files.end(), [&](const SourceFile& f) {
            return f.path.starts_with(top);
        });
        if (!oneFolder || !has(top + "manifest.json")) throw InstallError("no manifest.json in the package");
        prefix = top;
    }
    uint64_t total = 0;
    for (const SourceFile& f : files) {
        if (f.size > kMaxFileBytes) throw InstallError(f.path + " is too large");
        total += f.size;
    }
    if (total > kMaxPackageBytes) throw InstallError("the package is too large");

    std::vector<std::pair<std::string, std::string>> contents;   // path inside the package -> bytes
    contents.reserve(files.size());
    for (const SourceFile& f : files) contents.emplace_back(f.path.substr(prefix.size()), f.read());
    // Two entries that land on one file (a zip may name a file twice; Windows and macOS ignore case) would let one
    // file be checked and the other installed.
    std::set<std::string> seen;
    for (const auto& c : contents) {
        std::string folded = c.first;
        for (char& ch : folded) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (!seen.insert(folded).second) throw InstallError("the package holds " + c.first + " twice");
    }
    const auto manifestFile = std::find_if(contents.begin(), contents.end(), [](const auto& c) { return c.first == "manifest.json"; });
    Manifest manifest;
    try {
        manifest = parseManifest(manifestFile->second);
    } catch (const ManifestError& e) {
        throw InstallError(e.what());
    }
    if (std::none_of(contents.begin(), contents.end(), [&](const auto& c) { return c.first == manifest.entry; }))
        throw InstallError("the entry script " + manifest.entry + " is not in the package");

    std::lock_guard lock(mutex_);
    fs::create_directories(root_, ec);
    const fs::path staging = root_ / (".staging-" + crypto::hex(crypto::randomBytes(4)));
    try {
        for (const auto& [path, data] : contents) writeFile(staging / fs::path(path), data);
    } catch (...) {
        fs::remove_all(staging, ec);
        throw;
    }
    const fs::path dir = root_ / manifest.id;
    const fs::path package = dir / "package";
    const fs::path old = dir / (".package-old-" + crypto::hex(crypto::randomBytes(4)));
    fs::create_directories(dir, ec);
    const bool update = fs::exists(package, ec);
    if (update) fs::rename(package, old, ec);
    if (ec) {
        fs::remove_all(staging, ec);
        throw InstallError("the installed version is in use and could not be replaced");
    }
    fs::rename(staging, package, ec);
    if (ec) {
        std::error_code ignore;
        if (update) fs::rename(old, package, ignore);
        fs::remove_all(staging, ignore);
        throw InstallError("the plugin's files could not be put in place");
    }
    if (update) fs::remove_all(old, ec);

    plugins_.erase(manifest.id);
    Plugin* p = find(manifest.id);
    if (!p) throw InstallError("the installed plugin does not load");
    if (!update || !fs::exists(dir / "state.json", ec)) {
        p->state = freshState();
        p->info.enabled = false;
    }
    p->info.installedMs = nowMs();
    saveState(*p);
    ST_LOG_INFO("plugins", "{} {} {}", update ? "updated" : "installed", manifest.id, manifest.version);
    return p->info.manifest;   // as read back from the installed package
}

bool Store::remove(const std::string& id) {
    std::lock_guard lock(mutex_);
    if (!find(id)) return false;
    plugins_.erase(id);
    std::error_code ec;
    fs::remove_all(root_ / id, ec);
    if (ec) ST_LOG_WARN("plugins", "{}: its folder could not be removed fully: {}", id, ec.message());
    ST_LOG_INFO("plugins", "removed {}", id);
    return true;
}

std::vector<Installed> Store::list() {
    std::lock_guard lock(mutex_);
    scan();
    std::vector<Installed> out;
    for (const auto& [id, p] : plugins_) out.push_back(p.info);
    return out;
}

std::optional<Installed> Store::get(const std::string& id) {
    std::lock_guard lock(mutex_);
    if (Plugin* p = find(id)) return p->info;
    return std::nullopt;
}

void Store::setEnabled(const std::string& id, bool enabled) {
    std::lock_guard lock(mutex_);
    Plugin& p = need(id);
    if (p.info.enabled == enabled) return;
    p.info.enabled = enabled;
    saveState(p);
}

std::string Store::entrySource(const std::string& id) {
    fs::path file;
    {
        std::lock_guard lock(mutex_);
        Plugin* p = find(id);
        if (!p) throw InstallError("no plugin \"" + id + "\"");
        file = p->info.dir / "package" / fs::path(p->info.manifest.entry);
    }
    return readText(file, kMaxFileBytes);
}

json Store::settings(const std::string& id, bool secrets) {
    std::lock_guard lock(mutex_);
    Plugin& p = need(id);
    json out = json::object();
    const json& values = p.state["settings"];
    const json& sealed = p.state["secrets"];
    for (const Setting& s : p.info.manifest.settings) {
        if (s.type == "secret") {
            const auto it = sealed.find(s.key);
            if (it == sealed.end() || !it->is_string()) {
                out[s.key] = nullptr;
            } else if (!secrets) {
                out[s.key] = "";
            } else {
                const auto blob = crypto::base64Decode(it->get<std::string>());
                const auto plain = blob ? secret::unprotect(*blob) : std::nullopt;
                if (!plain) ST_LOG_WARN("plugins", "{}: the secret setting {} could not be opened", id, s.key);
                out[s.key] = plain ? json(*plain) : json(nullptr);
            }
            continue;
        }
        const auto it = values.find(s.key);
        out[s.key] = it != values.end() ? *it : s.defaultValue;
    }
    return out;
}

void Store::setSettings(const std::string& id, const json& values) {
    if (!values.is_object()) throw StorageError("settings: not an object");
    std::lock_guard lock(mutex_);
    Plugin& p = need(id);
    json settings = p.state["settings"], secrets = p.state["secrets"];
    for (const auto& [key, v] : values.items()) {
        const Setting* s = p.info.manifest.setting(key);
        if (!s) throw StorageError("settings: no field \"" + key + "\"");
        if (v.is_null()) {
            settings.erase(key);
            secrets.erase(key);
            continue;
        }
        const bool text = s->type == "string" || s->type == "secret" || s->type == "select";
        if ((text && !v.is_string()) || (s->type == "boolean" && !v.is_boolean()) || (s->type == "number" && !v.is_number()))
            throw StorageError("settings: " + key + ": wrong type");
        if (text && v.get_ref<const std::string&>().size() > 8192) throw StorageError("settings: " + key + ": too long");
        if (s->type == "select" &&
            std::find(s->options.begin(), s->options.end(), v.get<std::string>()) == s->options.end())
            throw StorageError("settings: " + key + ": not one of the options");
        if (s->type == "secret") {
            const std::string& plain = v.get_ref<const std::string&>();
            if (plain.empty()) continue;   // the settings page shows a set secret as "": unchanged
            const auto blob = secret::protect(plain, L"ShadeTube plugin setting");
            if (!blob) throw StorageError("settings: " + key + ": could not be sealed");
            secrets[key] = crypto::base64Encode(*blob);
            continue;
        }
        settings[key] = v;
    }
    p.state["settings"] = std::move(settings);
    p.state["secrets"] = std::move(secrets);
    saveState(p);
}

std::vector<std::string> Store::missingSettings(const std::string& id) {
    std::lock_guard lock(mutex_);
    Plugin& p = need(id);
    std::vector<std::string> out;
    for (const Setting& s : p.info.manifest.settings) {
        if (!s.required) continue;
        const json& bag = p.state[s.type == "secret" ? "secrets" : "settings"];
        const auto it = bag.find(s.key);
        if ((it == bag.end() || !hasValue(*it)) && !hasValue(s.defaultValue)) out.push_back(s.key);
    }
    return out;
}

json& Store::storage(Plugin& p) {
    if (!p.storage) {
        p.storage = safefile::readJson(p.info.dir / "storage.json").value_or(json::object());
        p.storageBytes = 0;
        for (const auto& [k, v] : p.storage->items()) p.storageBytes += k.size() + v.dump().size();
    }
    return *p.storage;
}

void Store::saveStorage(Plugin& p) {
    if (!safefile::write(p.info.dir / "storage.json", p.storage->dump(), {.keepOld = true, .ticket = 0}))
        throw StorageError("storage: could not be saved");
}

json Store::storageGet(const std::string& id, const std::string& key) {
    std::lock_guard lock(mutex_);
    json& s = storage(need(id));
    const auto it = s.find(key);
    return it == s.end() ? json(nullptr) : *it;
}

void Store::storageSet(const std::string& id, const std::string& key, const json& value) {
    if (key.empty() || key.size() > kMaxKeyBytes) throw StorageError("storage: the key is empty or longer than 256 bytes");
    if (!validUtf8(key)) throw StorageError("storage: the key is not valid text");
    size_t size = 0;
    try {
        size = value.dump().size();
    } catch (const std::exception&) {
        throw StorageError("storage: the value holds text that is not valid (a lone surrogate?)");
    }
    if (size > kMaxValueBytes) throw StorageError("storage: a value is limited to 256 KB");
    std::lock_guard lock(mutex_);
    Plugin& p = need(id);
    json& s = storage(p);
    size_t bytes = p.storageBytes;
    if (const auto it = s.find(key); it != s.end()) bytes -= key.size() + it->dump().size();
    else if (s.size() >= kMaxKeys) throw StorageError("storage: too many keys");
    bytes += key.size() + size;
    if (bytes > kMaxStorageBytes) throw StorageError("storage: a plugin may keep at most 4 MB");
    // Changed in memory only once the file has it: a failed save leaves both as they were.
    std::optional<json> before;
    if (const auto it = s.find(key); it != s.end()) before = *it;
    s[key] = value;
    try {
        saveStorage(p);
    } catch (...) {
        if (before) s[key] = std::move(*before);
        else s.erase(key);
        throw;
    }
    p.storageBytes = bytes;
}

void Store::storageRemove(const std::string& id, const std::string& key) {
    std::lock_guard lock(mutex_);
    Plugin& p = need(id);
    json& s = storage(p);
    const auto it = s.find(key);
    if (it == s.end()) return;
    const size_t bytes = key.size() + it->dump().size();
    json before = std::move(*it);
    s.erase(it);
    try {
        saveStorage(p);
    } catch (...) {
        s[key] = std::move(before);
        throw;
    }
    p.storageBytes -= bytes;
}

void Store::storageClear(const std::string& id) {
    std::lock_guard lock(mutex_);
    Plugin& p = need(id);
    storage(p) = json::object();
    p.storageBytes = 0;
    saveStorage(p);
}

json& Store::secrets(Plugin& p) {
    if (!p.secrets) {
        p.secrets = safefile::readJson(p.info.dir / "secrets.json").value_or(json::object());
        if (!p.secrets->is_object()) p.secrets = json::object();
    }
    return *p.secrets;
}

void Store::saveSecrets(Plugin& p) {
    if (!safefile::write(p.info.dir / "secrets.json", p.secrets->dump(), {.keepOld = true, .ticket = 0}))
        throw StorageError("storage: the secrets could not be saved");
}

std::optional<std::string> Store::secretGet(const std::string& id, const std::string& key) {
    std::string blob64;
    {
        std::lock_guard lock(mutex_);
        const json& s = secrets(need(id));
        const auto it = s.find(key);
        if (it == s.end() || !it->is_string()) return std::nullopt;
        blob64 = it->get<std::string>();
    }
    const auto blob = crypto::base64Decode(blob64);
    auto plain = blob ? secret::unprotect(*blob) : std::nullopt;
    if (!plain) ST_LOG_WARN("plugins", "{}: the secret {} could not be opened", id, key);
    return plain;
}

void Store::secretSet(const std::string& id, const std::string& key, const std::string& value) {
    if (key.empty() || key.size() > kMaxKeyBytes) throw StorageError("storage: the key is empty or longer than 256 bytes");
    if (!validUtf8(key)) throw StorageError("storage: the key is not valid text");
    if (value.empty()) return secretRemove(id, key);
    if (value.size() > kMaxSecretBytes) throw StorageError("storage: a secret is limited to 64 KB");
    {
        std::lock_guard lock(mutex_);
        Plugin& p = need(id);
        const json& s = secrets(p);
        if (!s.contains(key) && s.size() >= kMaxSecrets) throw StorageError("storage: too many secrets (100 at most)");
    }
    // Sealing may wait on the keyring: outside the lock.
    const auto blob = secret::protect(value, L"ShadeTube plugin secret");
    if (!blob) throw StorageError("storage: the secret could not be sealed (no keyring or DPAPI)");
    std::lock_guard lock(mutex_);
    Plugin& p = need(id);
    json& s = secrets(p);
    if (!s.contains(key) && s.size() >= kMaxSecrets) throw StorageError("storage: too many secrets (100 at most)");
    std::optional<json> before;
    if (const auto it = s.find(key); it != s.end()) before = *it;
    s[key] = crypto::base64Encode(*blob);
    try {
        saveSecrets(p);
    } catch (...) {
        if (before) s[key] = std::move(*before);
        else s.erase(key);
        throw;
    }
}

void Store::secretRemove(const std::string& id, const std::string& key) {
    std::lock_guard lock(mutex_);
    Plugin& p = need(id);
    json& s = secrets(p);
    const auto it = s.find(key);
    if (it == s.end()) return;
    json before = std::move(*it);
    s.erase(it);
    try {
        saveSecrets(p);
    } catch (...) {
        s[key] = std::move(before);
        throw;
    }
}

void Store::secretsClear(const std::string& id) {
    std::lock_guard lock(mutex_);
    Plugin& p = need(id);
    secrets(p) = json::object();
    saveSecrets(p);
}

} // namespace st::plugins
