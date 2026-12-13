#pragma once
// Installed sync plugins on disk (docs/DEVELOPMENT.md 3.99), under <appData>/plugins:
//   <id>/package/        the plugin's files as installed (manifest.json, the entry script, anything else it ships)
//   <id>/state.json      {"enabled", "installed_ms", "settings": {...}, "secrets": {key: base64 of core/Secret's blob}}
//   <id>/storage.json    host.storage's keys and values (JSON values)
//   <id>/secrets.json    host.storage's secrets: {key: base64 of core/Secret's blob} (tokens the plugin refreshes itself)
// A new plugin is installed disabled; an update (same id) keeps its state and storage. Removing it deletes the folder.
//
// Installing reads a folder or a .zip: manifest.json at the top (or inside the one folder the archive holds), every
// path inside the package (no "..", no absolute path, no link), at most kMaxFiles files and kMaxPackageBytes in all,
// the entry script present. The files go to a staging folder first; a failed install leaves nothing behind.
//
// Any thread (one mutex). The JSON files are written through core/SafeFile.
#include "plugins/Manifest.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace st::plugins {

struct InstallError : std::runtime_error {
    using std::runtime_error::runtime_error;
};
// host.storage / settings misuse (a key too long, a value too large, a value that does not fit its setting).
struct StorageError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Installed {
    Manifest manifest;
    std::filesystem::path dir;   // <root>/<id>
    bool enabled = false;
    int64_t installedMs = 0;
};

class Store {
public:
    static constexpr size_t kMaxFiles = 500;
    static constexpr uint64_t kMaxPackageBytes = uint64_t{16} << 20;
    static constexpr uint64_t kMaxFileBytes = uint64_t{8} << 20;
    static constexpr size_t kMaxKeyBytes = 256;
    static constexpr size_t kMaxValueBytes = size_t{256} << 10;
    static constexpr size_t kMaxStorageBytes = size_t{4} << 20;
    static constexpr size_t kMaxKeys = 2000;
    static constexpr size_t kMaxSecrets = 100;
    static constexpr size_t kMaxSecretBytes = size_t{64} << 10;

    explicit Store(std::filesystem::path root);
    static std::filesystem::path defaultRoot();   // <appData>/plugins

    const std::filesystem::path& root() const { return root_; }

    // Throws InstallError with the reason. Returns the installed manifest.
    Manifest install(const std::filesystem::path& source);
    bool remove(const std::string& id);

    std::vector<Installed> list();
    std::optional<Installed> get(const std::string& id);
    void setEnabled(const std::string& id, bool enabled);
    // The entry script's text. Throws InstallError when the plugin or its entry is gone.
    std::string entrySource(const std::string& id);

    // Every field of the schema: its value, else its default, else null. Secrets: their plain value with `secrets`,
    // else "" when set and null when not (what the settings page shows).
    nlohmann::json settings(const std::string& id, bool secrets);
    // Sets the given fields (others keep their values). null removes a value. A secret's value is sealed with
    // core/Secret. Throws StorageError for an unknown key or a value of the wrong type.
    void setSettings(const std::string& id, const nlohmann::json& values);
    // The required fields that have no value (the plugin cannot run yet).
    std::vector<std::string> missingSettings(const std::string& id);

    // host.storage. get: null for a missing key. set: throws StorageError past the limits.
    nlohmann::json storageGet(const std::string& id, const std::string& key);
    void storageSet(const std::string& id, const std::string& key, const nlohmann::json& value);
    void storageRemove(const std::string& id, const std::string& key);
    void storageClear(const std::string& id);

    // host.storage.getSecret / setSecret / removeSecret: text sealed with core/Secret (DPAPI, the keyring), never kept
    // open on disk. get: nullopt for a missing key or one that no longer opens (another user, another machine).
    // set: "" removes the key; throws StorageError past the limits or when the text cannot be sealed.
    std::optional<std::string> secretGet(const std::string& id, const std::string& key);
    void secretSet(const std::string& id, const std::string& key, const std::string& value);
    void secretRemove(const std::string& id, const std::string& key);
    void secretsClear(const std::string& id);

private:
    struct Plugin {
        Installed info;
        nlohmann::json state;     // state.json
        std::optional<nlohmann::json> storage;   // loaded on first use
        size_t storageBytes = 0;
        std::optional<nlohmann::json> secrets;   // secrets.json, loaded on first use
    };
    Plugin* find(const std::string& id);   // loads the folder on first use; nullptr when not installed
    Plugin& need(const std::string& id);
    void scan();
    void saveState(Plugin& p);
    void saveStorage(Plugin& p);
    nlohmann::json& storage(Plugin& p);
    nlohmann::json& secrets(Plugin& p);
    void saveSecrets(Plugin& p);

    std::filesystem::path root_;
    std::mutex mutex_;
    std::map<std::string, Plugin> plugins_;
    bool scanned_ = false;
};

} // namespace st::plugins
