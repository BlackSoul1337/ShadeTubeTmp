#pragma once
// A sync plugin's manifest.json (docs/DEVELOPMENT.md 3.99): who it is, its entry script, what it may reach.
//
//   {
//     "id": "webhook-sync-sample",          // [a-z0-9][a-z0-9._-]{1,63}: the folder, the cookie profile, the outbox key
//     "name": "Webhook sync", "version": "1.0.0",
//     "api_version": 1,                      // kApiVersion; another one is refused
//     "entry": "main.js",                    // an ES module in the package, default-exporting the plugin object
//     "capabilities": ["library.sync"],
//     "permissions": {
//       "allowed_domains": ["api.example.com", "*.example.org"],   // host.http.fetch, webview start URLs and bridge
//       "webview": false
//     },
//     "settings_schema": [ {"key": "url", "type": "string", "label": "Webhook URL", "required": true}, ... ]
//   }
//
// settings_schema is a list of fields (type string | secret | boolean | number | select with "options"), or a JSON
// Schema object ({"properties": {...}, "required": [...]}: "format": "password" makes a secret, "enum" a select).
#include <nlohmann/json.hpp>

#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace st::plugins {

inline constexpr int kApiVersion = 1;

struct ManifestError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Setting {
    std::string key;
    std::string type;          // "string" | "secret" | "boolean" | "number" | "select"
    std::string label, description;
    nlohmann::json defaultValue;   // null = none
    std::vector<std::string> options;   // select
    bool required = false;
};

struct Manifest {
    std::string id, name, version, description, author, entry;
    int apiVersion = 0;
    std::vector<std::string> capabilities;
    std::vector<std::string> allowedDomains;   // lowercase; "*.x.y" = any subdomain of x.y (not x.y itself)
    bool webview = false;
    std::vector<Setting> settings;

    const Setting* setting(std::string_view key) const;
    nlohmann::json toJson() const;   // the normalized manifest (settings_schema as the list form)
};

// Throws ManifestError with what is wrong ("manifest: <field>: ...").
Manifest parseManifest(std::string_view text);

bool validId(std::string_view id);
// A path inside a package: relative, '/' separated, no empty / "." / ".." part, no drive or backslash, printable ASCII.
bool safeRelativePath(std::string_view path);
// UTF-8 without overlong forms or surrogates (what JSON may hold).
bool validUtf8(std::string_view s);

// The lowercase host of an http(s) URL (no brackets for IPv6, no trailing dot); "" when it is not one.
std::string urlHost(std::string_view url);
bool urlIsHttps(std::string_view url);
// Whether `host` is on the list: an exact name, or "*.suffix" for any name below the suffix.
bool hostAllowed(const std::vector<std::string>& domains, std::string_view host);

} // namespace st::plugins
