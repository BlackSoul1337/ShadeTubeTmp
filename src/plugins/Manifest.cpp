#include "plugins/Manifest.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <format>

namespace st::plugins {

using nlohmann::json;

namespace {

constexpr size_t kMaxText = 200;
constexpr size_t kMaxDomains = 64;
constexpr size_t kMaxSettings = 64;

[[noreturn]] void fail(std::string_view field, std::string_view what) {
    throw ManifestError(std::format("manifest: {}: {}", field, what));
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string text(const json& j, const char* key, bool required, size_t max = kMaxText) {
    const auto it = j.find(key);
    if (it == j.end() || it->is_null()) {
        if (required) fail(key, "missing");
        return {};
    }
    if (!it->is_string()) fail(key, "not a string");
    std::string s = it->get<std::string>();
    if (required && s.empty()) fail(key, "empty");
    if (s.size() > max) fail(key, "too long");
    return s;
}

// A host name pattern of allowed_domains: letters, digits, '-' and '.', or "*." in front; at least one dot.
bool validDomain(std::string_view d) {
    if (d.starts_with("*.")) d.remove_prefix(2);
    if (d.empty() || d.size() > 253 || d.front() == '.' || d.back() == '.' || d.find("..") != std::string_view::npos)
        return false;
    if (d.find('.') == std::string_view::npos && d != "localhost") return false;
    return std::all_of(d.begin(), d.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.';
    });
}

bool validKey(std::string_view k) {
    return !k.empty() && k.size() <= 64 && std::all_of(k.begin(), k.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.';
    });
}

Setting parseSetting(const json& f, std::string key, bool required) {
    const std::string where = "settings_schema." + key;
    if (!f.is_object()) fail(where, "not an object");
    Setting s;
    s.key = std::move(key);
    if (!validKey(s.key)) fail(where, "invalid key");
    std::string type = f.value("type", std::string("string"));
    if (f.value("format", std::string()) == "password" || f.value("secret", false) || f.value("x-secret", false))
        type = "secret";
    if (f.contains("enum") || f.contains("options")) type = type == "secret" ? type : "select";
    if (type == "integer") type = "number";
    if (type != "string" && type != "secret" && type != "boolean" && type != "number" && type != "select")
        fail(where, "unknown type \"" + type + "\"");
    s.type = std::move(type);
    s.label = f.contains("label") ? text(f, "label", false) : text(f, "title", false);
    if (s.label.empty()) s.label = s.key;
    s.description = text(f, "description", false, 1000);
    s.required = required || f.value("required", false) == true;
    if (const auto it = f.find("default"); it != f.end()) s.defaultValue = *it;
    const json* options = f.contains("options") ? &f["options"] : f.contains("enum") ? &f["enum"] : nullptr;
    if (s.type == "select") {
        if (!options || !options->is_array() || options->empty() || options->size() > 100) fail(where, "a select needs options");
        for (const json& o : *options) {
            if (o.is_string()) s.options.push_back(o.get<std::string>());
            else if (o.is_object() && o.contains("value") && o["value"].is_string()) s.options.push_back(o["value"].get<std::string>());
            else fail(where, "an option is not a string");
        }
    }
    const json& d = s.defaultValue;
    if (!d.is_null()) {
        const bool ok = (s.type == "boolean" && d.is_boolean()) || (s.type == "number" && d.is_number()) ||
                        ((s.type == "string" || s.type == "select") && d.is_string());
        if (!ok || s.type == "secret") fail(where, "default does not fit the type");
        if (s.type == "select" && std::find(s.options.begin(), s.options.end(), d.get<std::string>()) == s.options.end())
            fail(where, "default is not one of the options");
    }
    return s;
}

} // namespace

const Setting* Manifest::setting(std::string_view key) const {
    for (const Setting& s : settings)
        if (s.key == key) return &s;
    return nullptr;
}

json Manifest::toJson() const {
    json schema = json::array();
    for (const Setting& s : settings) {
        json f = {{"key", s.key}, {"type", s.type}, {"label", s.label}, {"required", s.required}};
        if (!s.description.empty()) f["description"] = s.description;
        if (!s.defaultValue.is_null()) f["default"] = s.defaultValue;
        if (!s.options.empty()) f["options"] = s.options;
        schema.push_back(std::move(f));
    }
    return {{"id", id},
            {"name", name},
            {"version", version},
            {"description", description},
            {"author", author},
            {"api_version", apiVersion},
            {"entry", entry},
            {"capabilities", capabilities},
            {"permissions", {{"allowed_domains", allowedDomains}, {"webview", webview}}},
            {"settings_schema", std::move(schema)}};
}

bool validId(std::string_view id) {
    if (id.size() < 2 || id.size() > 64) return false;
    if (!((id[0] >= 'a' && id[0] <= 'z') || (id[0] >= '0' && id[0] <= '9'))) return false;
    return std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
    });
}

namespace {
bool reservedName(std::string_view part) {
    std::string base(part.substr(0, part.find('.')));
    for (char& c : base) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (base == "CON" || base == "PRN" || base == "AUX" || base == "NUL" || base == "CONIN$" || base == "CONOUT$") return true;
    return base.size() == 4 && (base.starts_with("COM") || base.starts_with("LPT")) && base[3] >= '0' && base[3] <= '9';
}
} // namespace

bool validUtf8(std::string_view s) {
    size_t i = 0;
    while (i < s.size()) {
        const auto c = static_cast<unsigned char>(s[i]);
        size_t n = 0;
        uint32_t cp = 0;
        if (c < 0x80) {
            ++i;
            continue;
        }
        if ((c & 0xE0) == 0xC0) {
            n = 1;
            cp = c & 0x1F;
        } else if ((c & 0xF0) == 0xE0) {
            n = 2;
            cp = c & 0x0F;
        } else if ((c & 0xF8) == 0xF0) {
            n = 3;
            cp = c & 0x07;
        } else {
            return false;
        }
        if (i + n >= s.size()) return false;
        for (size_t k = 1; k <= n; ++k) {
            const auto d = static_cast<unsigned char>(s[i + k]);
            if ((d & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (d & 0x3F);
        }
        if ((n == 1 && cp < 0x80) || (n == 2 && cp < 0x800) || (n == 3 && (cp < 0x10000 || cp > 0x10FFFF)) ||
            (cp >= 0xD800 && cp <= 0xDFFF))
            return false;
        i += n + 1;
    }
    return true;
}

bool safeRelativePath(std::string_view path) {
    if (path.empty() || path.size() > 200 || path.front() == '/') return false;
    size_t start = 0;
    for (;;) {
        const size_t slash = path.find('/', start);
        const std::string_view part = path.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
        if (part.empty() || part == "." || part == "..") return false;
        // Windows drops a trailing dot and treats device names (with any extension) as devices.
        if (part.back() == '.' || reservedName(part)) return false;
        if (slash == std::string_view::npos) break;
        start = slash + 1;
    }
    return std::all_of(path.begin(), path.end(), [](char c) {
        return c > 0x20 && c < 0x7F && c != '\\' && c != ':' && c != '*' && c != '?' && c != '"' && c != '<' && c != '>' && c != '|';
    });
}

Manifest parseManifest(std::string_view textIn) {
    json j;
    try {
        j = json::parse(textIn);
    } catch (const std::exception& e) {
        throw ManifestError(std::string("manifest: not JSON: ") + e.what());
    }
    if (!j.is_object()) throw ManifestError("manifest: not a JSON object");
    Manifest m;
    m.id = text(j, "id", true, 64);
    if (!validId(m.id)) fail("id", "only a-z, 0-9, '.', '_', '-' (2 to 64, starting with a letter or digit)");
    m.name = text(j, "name", true);
    m.version = text(j, "version", true, 64);
    m.description = text(j, "description", false, 2000);
    m.author = text(j, "author", false);
    const auto api = j.find("api_version");
    if (api == j.end() || !api->is_number_integer()) fail("api_version", "missing or not a whole number");
    m.apiVersion = api->get<int>();
    if (m.apiVersion != kApiVersion)
        fail("api_version", std::format("{} is not supported (this app runs plugins for version {})", m.apiVersion, kApiVersion));
    m.entry = j.contains("entry") ? text(j, "entry", true) : "main.js";
    if (!safeRelativePath(m.entry) || !(m.entry.ends_with(".js") || m.entry.ends_with(".mjs")))
        fail("entry", "a relative path to a .js file inside the package");

    if (const auto it = j.find("capabilities"); it != j.end() && !it->is_null()) {
        if (!it->is_array() || it->size() > 32) fail("capabilities", "not a list");
        for (const json& c : *it) {
            if (!c.is_string() || !validKey(c.get<std::string>())) fail("capabilities", "an entry is not a name");
            m.capabilities.push_back(c.get<std::string>());
        }
    }
    if (const auto it = j.find("permissions"); it != j.end() && !it->is_null()) {
        if (!it->is_object()) fail("permissions", "not an object");
        if (const auto d = it->find("allowed_domains"); d != it->end() && !d->is_null()) {
            if (!d->is_array() || d->size() > kMaxDomains) fail("permissions.allowed_domains", "not a list (at most 64)");
            for (const json& e : *d) {
                if (!e.is_string()) fail("permissions.allowed_domains", "an entry is not a string");
                std::string domain = lower(e.get<std::string>());
                if (!validDomain(domain)) fail("permissions.allowed_domains", "\"" + domain + "\" is not a host name");
                if (std::find(m.allowedDomains.begin(), m.allowedDomains.end(), domain) == m.allowedDomains.end())
                    m.allowedDomains.push_back(std::move(domain));
            }
        }
        if (const auto w = it->find("webview"); w != it->end() && !w->is_null()) {
            if (!w->is_boolean()) fail("permissions.webview", "not true / false");
            m.webview = w->get<bool>();
        }
    }
    if (const auto it = j.find("settings_schema"); it != j.end() && !it->is_null()) {
        if (it->is_array()) {
            if (it->size() > kMaxSettings) fail("settings_schema", "too many fields");
            for (const json& f : *it) {
                if (!f.is_object() || !f.contains("key") || !f["key"].is_string()) fail("settings_schema", "a field without a key");
                m.settings.push_back(parseSetting(f, f["key"].get<std::string>(), false));
            }
        } else if (it->is_object()) {
            const json props = it->value("properties", json::object());
            if (!props.is_object() || props.size() > kMaxSettings) fail("settings_schema", "properties is not an object");
            std::vector<std::string> required;
            if (const auto r = it->find("required"); r != it->end() && r->is_array())
                for (const json& k : *r)
                    if (k.is_string()) required.push_back(k.get<std::string>());
            for (const auto& [key, f] : props.items())
                m.settings.push_back(parseSetting(f, key, std::find(required.begin(), required.end(), key) != required.end()));
        } else {
            fail("settings_schema", "neither a list nor an object");
        }
        for (size_t i = 0; i < m.settings.size(); ++i)
            for (size_t k = i + 1; k < m.settings.size(); ++k)
                if (m.settings[i].key == m.settings[k].key) fail("settings_schema", "the key \"" + m.settings[i].key + "\" twice");
    }
    return m;
}

std::string urlHost(std::string_view url) {
    const size_t colon = url.find("://");
    if (colon == std::string_view::npos) return {};
    const std::string scheme = lower(url.substr(0, colon));
    if (scheme != "http" && scheme != "https") return {};
    // Anything two URL parsers may read differently is refused, not interpreted: a backslash, a space or control
    // character, and user info ("user@host") or an escape in the host. The allow-list must see the host that is
    // connected to, whichever parser the platform's transport uses.
    if (std::any_of(url.begin(), url.end(), [](char c) {
            const auto u = static_cast<unsigned char>(c);
            return u <= 0x20 || u == 0x7F || c == '\\';
        }))
        return {};
    std::string_view rest = url.substr(colon + 3);
    rest = rest.substr(0, rest.find_first_of("/?#"));
    if (rest.find_first_of("@%") != std::string_view::npos) return {};
    if (rest.starts_with('[')) {
        const size_t close = rest.find(']');
        if (close == std::string_view::npos) return {};
        return lower(rest.substr(1, close - 1));
    }
    rest = rest.substr(0, rest.find(':'));
    while (!rest.empty() && rest.back() == '.') rest.remove_suffix(1);
    return lower(rest);
}

bool urlIsHttps(std::string_view url) { return lower(url.substr(0, 8)) == "https://"; }

bool hostAllowed(const std::vector<std::string>& domains, std::string_view hostIn) {
    std::string host = lower(hostIn);
    while (!host.empty() && host.back() == '.') host.pop_back();
    if (host.empty()) return false;
    for (const std::string& d : domains) {
        if (d.starts_with("*.")) {
            const std::string_view suffix = std::string_view(d).substr(1);   // ".example.org"
            if (host.size() > suffix.size() && host.ends_with(suffix)) return true;
        } else if (host == d) {
            return true;
        }
    }
    return false;
}

} // namespace st::plugins
