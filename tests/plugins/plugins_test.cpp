// plugins_test: checks for the sync plugins (src/plugins, core/Crypto, http::sendLimited; docs/DEVELOPMENT.md 3.99).
//
//   crypto    : SHA-256 / HMAC-SHA256 test vectors, base64 both ways (padding, URL-safe, garbage), UUID v4 form
//   manifest  : a valid manifest, each field's checks, settings_schema in both forms, allowed_domains matching
//   store     : install from a folder and a .zip (a zipped folder too), unsafe paths and links refused, a missing entry,
//               an update keeps settings and storage, secrets sealed on disk, storage limits, remove
//   runtime   : default and named exports, promises, a throw and a rejection, a missing method, deadlines and cancel,
//               pullLibrary's pages by cursor
//               (the module is reloaded afterwards), the memory cap, no imports / std / os, host and console frozen
//   form      : the settings page's form (plugins::formValues) saved through Store::setSettings: select and string
//               fields at their defaults, changed and emptied, numbers, a kept secret; what state.json then holds
//   host      : host.log into the buffer, host.storage across runtimes, getSettings, host.crypto
//   fetch     : a local server: GET / POST, json bodies, headers, a 404 with its body, the size cap, redirects (same
//               host followed, another host refused before any request, 303 turns into GET, 307 keeps the body,
//               Authorization dropped across origins), https required and local addresses refused without allowLocal
//   webview   : host.webview over a fake platform view: only with "webview": true, the options' checks, the bridge
//               (nonce, top frame, allowed origins), resolve / reject / done_url / closed by the user, timeouts,
//               cancel, one view at a time, the view going away (webview_interrupted), clearSession's profile
// Offline: a temp folder (SHADETUBE_DATA_DIR) and a server on 127.0.0.1.
#include "core/Crypto.h"
#include "core/Http.h"
#include "plugins/Host.h"
#include "plugins/Manifest.h"
#include "plugins/Runtime.h"
#include "plugins/SettingsForm.h"
#include "plugins/Store.h"
#include "plugins/WebView.h"
#include "plugins/Zip.h"

#include "../TestSocket.h"

#include <YoutubeExplode/Exceptions.hpp>
#include "../common/TestPlatform.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <vector>

using namespace st;
using namespace st::plugins;
using nlohmann::json;
namespace fs = std::filesystem;

static int g_failures = 0;
#define CHECK(cond)                                                                                                \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                                          \
            ++g_failures;                                                                                          \
        }                                                                                                          \
    } while (0)

static fs::path g_dir;

static void writeFile(const fs::path& file, const std::string& data) {
    fs::create_directories(file.parent_path());
    std::ofstream f(file, std::ios::binary | std::ios::trunc);
    f.write(data.data(), static_cast<std::streamsize>(data.size()));
}

static std::string readFile(const fs::path& file) {
    std::ifstream f(file, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

// A stored (uncompressed) ZIP of `files` (path -> bytes), as any zip tool can write.
static void writeZip(const fs::path& file, const std::vector<std::pair<std::string, std::string>>& files) {
    std::string out, cd;
    auto u16 = [](std::string& s, uint32_t v) {
        s += static_cast<char>(v & 0xFF);
        s += static_cast<char>((v >> 8) & 0xFF);
    };
    auto u32 = [&](std::string& s, uint32_t v) {
        u16(s, v & 0xFFFF);
        u16(s, v >> 16);
    };
    for (const auto& [name, data] : files) {
        const uint32_t crc = zip::crc32(data.data(), data.size());
        const uint32_t local = static_cast<uint32_t>(out.size());
        u32(out, 0x04034b50);
        u16(out, 20);
        u16(out, 0);
        u16(out, 0);
        u16(out, 0);
        u16(out, 0);
        u32(out, crc);
        u32(out, static_cast<uint32_t>(data.size()));
        u32(out, static_cast<uint32_t>(data.size()));
        u16(out, static_cast<uint32_t>(name.size()));
        u16(out, 0);
        out += name;
        out += data;
        u32(cd, 0x02014b50);
        u16(cd, 20);
        u16(cd, 20);
        u16(cd, 0);
        u16(cd, 0);
        u16(cd, 0);
        u16(cd, 0);
        u32(cd, crc);
        u32(cd, static_cast<uint32_t>(data.size()));
        u32(cd, static_cast<uint32_t>(data.size()));
        u16(cd, static_cast<uint32_t>(name.size()));
        u16(cd, 0);
        u16(cd, 0);
        u16(cd, 0);
        u16(cd, 0);
        u32(cd, 0);
        u32(cd, local);
        cd += name;
    }
    const uint32_t cdOffset = static_cast<uint32_t>(out.size());
    out += cd;
    u32(out, 0x06054b50);
    u16(out, 0);
    u16(out, 0);
    u16(out, static_cast<uint32_t>(files.size()));
    u16(out, static_cast<uint32_t>(files.size()));
    u32(out, static_cast<uint32_t>(cd.size()));
    u32(out, cdOffset);
    u16(out, 0);
    writeFile(file, out);
}

static std::string manifestJson(const std::string& id, json extra = json::object()) {
    json m = {{"id", id},
              {"name", "Test " + id},
              {"version", "1.0.0"},
              {"api_version", 1},
              {"entry", "main.js"},
              {"capabilities", {"library.sync"}},
              {"permissions", {{"allowed_domains", {"localhost", "api.example.com"}}, {"webview", false}}},
              {"settings_schema",
               {{{"key", "endpoint"}, {"type", "string"}, {"label", "Endpoint"}, {"required", true}},
                {{"key", "token"}, {"type", "secret"}, {"label", "Token"}},
                {{"key", "mode"}, {"type", "select"}, {"options", {"fast", "safe"}}, {"default", "safe"}},
                {{"key", "verbose"}, {"type", "boolean"}, {"default", false}}}}};
    for (const auto& [k, v] : extra.items()) m[k] = v;
    return m.dump();
}

// ---- crypto ------------------------------------------------------------------------------------------------------

static void testCrypto() {
    std::printf("crypto\n");
    CHECK(crypto::sha256Hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(crypto::sha256Hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    // RFC 4231 test case 2
    CHECK(crypto::hex(crypto::hmacSha256("Jefe", "what do ya want for nothing?")) ==
          "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    CHECK(crypto::hex(crypto::hmacSha256("", "")) == "b613679a0814d9ec772f95d778c35fc5ff1697c493715653c6c712144292c5ad");
    CHECK(crypto::base64Encode("") == "");
    CHECK(crypto::base64Encode("f") == "Zg==");
    CHECK(crypto::base64Encode("fo") == "Zm8=");
    CHECK(crypto::base64Encode("foobar") == "Zm9vYmFy");
    CHECK(crypto::base64Decode("Zm9vYmFy") == std::optional<std::string>("foobar"));
    CHECK(crypto::base64Decode("Zg==") == std::optional<std::string>("f"));
    CHECK(crypto::base64Decode("Zg") == std::optional<std::string>("f"));
    CHECK(crypto::base64Decode("Zm8\n=") == std::optional<std::string>("fo"));
    CHECK(crypto::base64Decode("-_8") == std::optional<std::string>(std::string("\xfb\xff")));
    CHECK(!crypto::base64Decode("Z"));
    CHECK(!crypto::base64Decode("Zm9v!"));
    CHECK(!crypto::base64Decode("Zg==Zg"));
    const std::string bin = crypto::randomBytes(257);
    CHECK(bin.size() == 257);
    CHECK(crypto::base64Decode(crypto::base64Encode(bin)) == std::optional<std::string>(bin));
    const std::string a = crypto::uuidV4(), b = crypto::uuidV4();
    CHECK(a != b);
    CHECK(a.size() == 36 && a[8] == '-' && a[13] == '-' && a[14] == '4' && a[18] == '-' && a[23] == '-');
    CHECK(a[19] == '8' || a[19] == '9' || a[19] == 'a' || a[19] == 'b');
}

// ---- manifest ----------------------------------------------------------------------------------------------------

static bool refused(const std::string& text, const std::string& word) {
    try {
        parseManifest(text);
        return false;
    } catch (const ManifestError& e) {
        if (std::string(e.what()).find(word) == std::string::npos) {
            std::printf("    (the error was: %s)\n", e.what());
            return false;
        }
        return true;
    }
}

static void testManifest() {
    std::printf("manifest\n");
    const Manifest m = parseManifest(manifestJson("webhook-sync"));
    CHECK(m.id == "webhook-sync" && m.apiVersion == 1 && m.entry == "main.js");
    CHECK(m.allowedDomains.size() == 2 && !m.webview);
    CHECK(m.settings.size() == 4);
    CHECK(m.setting("token") && m.setting("token")->type == "secret");
    CHECK(m.setting("mode") && m.setting("mode")->options.size() == 2 && m.setting("mode")->defaultValue == "safe");
    CHECK(m.setting("endpoint") && m.setting("endpoint")->required);
    CHECK(parseManifest(m.toJson().dump()).settings.size() == 4);   // round trip

    CHECK(refused(manifestJson("Bad Id"), "id"));
    CHECK(refused(manifestJson("x"), "id"));
    CHECK(refused(manifestJson("ok-id", {{"api_version", 2}}), "api_version"));
    CHECK(refused(manifestJson("ok-id", {{"entry", "../main.js"}}), "entry"));
    CHECK(refused(manifestJson("ok-id", {{"entry", "/abs/main.js"}}), "entry"));
    CHECK(refused(manifestJson("ok-id", {{"entry", "main.py"}}), "entry"));
    CHECK(refused(manifestJson("ok-id", {{"permissions", {{"allowed_domains", {"http://x.com"}}}}}), "allowed_domains"));
    CHECK(refused(manifestJson("ok-id", {{"permissions", {{"allowed_domains", {"com"}}}}}), "allowed_domains"));
    CHECK(refused(manifestJson("ok-id", {{"permissions", {{"webview", "yes"}}}}), "webview"));
    CHECK(refused(manifestJson("ok-id", {{"settings_schema", {{{"key", "a"}, {"type", "color"}}}}}), "type"));
    CHECK(refused(manifestJson("ok-id", {{"settings_schema", {{{"key", "a"}}, {{"key", "a"}}}}}), "twice"));
    CHECK(refused(manifestJson("ok-id", {{"settings_schema", {{{"key", "a"}, {"type", "select"}}}}}), "options"));
    CHECK(refused("{not json", "JSON"));
    CHECK(refused("[]", "object"));
    {
        json schema = {{"type", "object"},
                       {"required", {"user"}},
                       {"properties",
                        {{"user", {{"type", "string"}, {"title", "User"}}},
                         {"password", {{"type", "string"}, {"format", "password"}}},
                         {"region", {{"type", "string"}, {"enum", {"eu", "us"}}}}}}};
        const Manifest s = parseManifest(manifestJson("schema-form", {{"settings_schema", schema}}));
        CHECK(s.settings.size() == 3);
        CHECK(s.setting("user") && s.setting("user")->required && s.setting("user")->label == "User");
        CHECK(s.setting("password") && s.setting("password")->type == "secret");
        CHECK(s.setting("region") && s.setting("region")->type == "select");
    }
    const std::vector<std::string> domains = {"api.example.com", "*.example.org"};
    CHECK(hostAllowed(domains, "api.example.com"));
    CHECK(hostAllowed(domains, "API.Example.com."));
    CHECK(!hostAllowed(domains, "example.com"));
    CHECK(!hostAllowed(domains, "evilapi.example.com"));
    CHECK(!hostAllowed(domains, "api.example.com.evil.net"));
    CHECK(hostAllowed(domains, "a.b.example.org"));
    CHECK(!hostAllowed(domains, "example.org"));
    CHECK(!hostAllowed(domains, "badexample.org"));
    CHECK(urlHost("https://API.example.com.:8443/x?y#z") == "api.example.com");
    // What two parsers may read differently is refused outright.
    CHECK(urlHost("https://user:pw@api.example.com/") == "");
    CHECK(urlHost("https://evil.com\\@api.example.com/") == "");
    CHECK(urlHost("https://api.example.com%2eevil.net/") == "");
    CHECK(urlHost("https://api.example.com /x") == "");
    CHECK(urlHost("https://api.example.com/x#@evil.net") == "api.example.com");
    CHECK(urlHost("http://[::1]:80/") == "::1");
    CHECK(urlHost("ftp://x.com/") == "");
    CHECK(safeRelativePath("lib/util.js") && !safeRelativePath("a/../b") && !safeRelativePath("a//b") &&
          !safeRelativePath("C:/x") && !safeRelativePath("a\\b") && !safeRelativePath("./a"));
    CHECK(!safeRelativePath("CON") && !safeRelativePath("lib/com1.js") && !safeRelativePath("aux.txt") &&
          !safeRelativePath("main.js.") && safeRelativePath("console.js") && safeRelativePath("com10.js"));
    CHECK(validUtf8("ascii") && validUtf8("ünï €") && validUtf8("\xF0\x9F\x8E\xB5"));
    CHECK(!validUtf8("\xFF") && !validUtf8("\xC0\xAF") && !validUtf8("\xED\xA0\x80") && !validUtf8("\xE2\x82"));
}

// ---- store -------------------------------------------------------------------------------------------------------

static const char kEchoPlugin[] = R"JS(
export default {
  async init() { return { ok: true }; },
  getStatus() { return { authenticated: false, version: host.plugin.version }; },
};
)JS";

static bool installRefused(Store& store, const fs::path& source, const std::string& word) {
    try {
        store.install(source);
        return false;
    } catch (const InstallError& e) {
        if (std::string(e.what()).find(word) == std::string::npos) {
            std::printf("    (the error was: %s)\n", e.what());
            return false;
        }
        return true;
    }
}

static void testStore() {
    std::printf("store\n");
    const fs::path root = g_dir / "store";
    Store store(root);
    // From a folder.
    const fs::path src = g_dir / "src-folder";
    writeFile(src / "manifest.json", manifestJson("folder-plugin"));
    writeFile(src / "main.js", kEchoPlugin);
    writeFile(src / "lib" / "extra.txt", "x");
    const Manifest m = store.install(src);
    CHECK(m.id == "folder-plugin");
    CHECK(fs::exists(root / "folder-plugin" / "package" / "lib" / "extra.txt"));
    auto got = store.get("folder-plugin");
    CHECK(got && !got->enabled);
    store.setEnabled("folder-plugin", true);
    CHECK(store.get("folder-plugin")->enabled);
    CHECK(store.entrySource("folder-plugin") == kEchoPlugin);

    // Settings: defaults, required, a secret sealed on disk.
    json s = store.settings("folder-plugin", true);
    CHECK(s["mode"] == "safe" && s["verbose"] == false && s["endpoint"].is_null() && s["token"].is_null());
    CHECK(store.missingSettings("folder-plugin") == std::vector<std::string>{"endpoint"});
    store.setSettings("folder-plugin", {{"endpoint", "https://api.example.com/hook"}, {"token", "s3cr3t-value"}, {"mode", "fast"}});
    CHECK(store.missingSettings("folder-plugin").empty());
    s = store.settings("folder-plugin", true);
    CHECK(s["token"] == "s3cr3t-value" && s["mode"] == "fast");
    CHECK(store.settings("folder-plugin", false)["token"] == "");
    CHECK(readFile(root / "folder-plugin" / "state.json").find("s3cr3t-value") == std::string::npos);
    store.setSettings("folder-plugin", {{"token", ""}});   // "" keeps a secret
    CHECK(store.settings("folder-plugin", true)["token"] == "s3cr3t-value");
    bool threw = false;
    try {
        store.setSettings("folder-plugin", {{"mode", "turbo"}});
    } catch (const StorageError&) {
        threw = true;
    }
    CHECK(threw);
    threw = false;
    try {
        store.setSettings("folder-plugin", {{"nope", 1}});
    } catch (const StorageError&) {
        threw = true;
    }
    CHECK(threw);

    // Storage and its limits.
    store.storageSet("folder-plugin", "cursor", json{{"page", 3}});
    CHECK(store.storageGet("folder-plugin", "cursor")["page"] == 3);
    CHECK(store.storageGet("folder-plugin", "missing").is_null());
    threw = false;
    try {
        store.storageSet("folder-plugin", std::string(300, 'k'), 1);
    } catch (const StorageError&) {
        threw = true;
    }
    CHECK(threw);
    threw = false;
    try {
        store.storageSet("folder-plugin", "big", std::string(Store::kMaxValueBytes + 10, 'x'));
    } catch (const StorageError&) {
        threw = true;
    }
    CHECK(threw);

    // An update from a zipped folder keeps the settings and the storage.
    writeZip(g_dir / "update.zip", {{"folder-plugin/manifest.json", manifestJson("folder-plugin", {{"version", "1.1.0"}})},
                                    {"folder-plugin/main.js", kEchoPlugin},
                                    {"__MACOSX/folder-plugin/._main.js", "junk"}});
    CHECK(store.install(g_dir / "update.zip").version == "1.1.0");
    CHECK(store.get("folder-plugin")->manifest.version == "1.1.0");
    CHECK(store.get("folder-plugin")->enabled);
    CHECK(store.settings("folder-plugin", true)["token"] == "s3cr3t-value");
    CHECK(store.storageGet("folder-plugin", "cursor")["page"] == 3);
    CHECK(!fs::exists(root / "folder-plugin" / "package" / "lib"));   // the old version's files are gone

    // A fresh Store over the same folder sees it.
    {
        Store again(root);
        const auto list = again.list();
        CHECK(list.size() == 1 && list[0].manifest.id == "folder-plugin" && list[0].enabled);
        CHECK(again.storageGet("folder-plugin", "cursor")["page"] == 3);
    }

    // Unsafe packages.
    writeZip(g_dir / "slip.zip", {{"manifest.json", manifestJson("slip")}, {"main.js", "export default {}"}, {"../evil.js", "x"}});
    CHECK(installRefused(store, g_dir / "slip.zip", "may not hold"));
    writeZip(g_dir / "abs.zip", {{"manifest.json", manifestJson("abs")}, {"main.js", "x"}, {"/etc/evil", "x"}});
    CHECK(installRefused(store, g_dir / "abs.zip", "may not hold"));
    writeZip(g_dir / "noentry.zip", {{"manifest.json", manifestJson("noentry")}});
    CHECK(installRefused(store, g_dir / "noentry.zip", "entry"));
    writeZip(g_dir / "nomanifest.zip", {{"main.js", "x"}});
    CHECK(installRefused(store, g_dir / "nomanifest.zip", "manifest.json"));
    writeZip(g_dir / "badid.zip", {{"manifest.json", manifestJson("Bad Id")}, {"main.js", "x"}});
    CHECK(installRefused(store, g_dir / "badid.zip", "id"));
    // The same file twice (checked one, installed the other), by name or as Windows / macOS see it.
    writeZip(g_dir / "twice.zip", {{"manifest.json", manifestJson("twice")},
                                   {"main.js", "x"},
                                   {"manifest.json", manifestJson("twice", {{"name", "Other"}})}});
    CHECK(installRefused(store, g_dir / "twice.zip", "twice"));
    writeZip(g_dir / "case.zip", {{"manifest.json", manifestJson("case")}, {"main.js", "x"}, {"Main.js", "y"}});
    CHECK(installRefused(store, g_dir / "case.zip", "twice"));
    writeZip(g_dir / "dot.zip", {{"manifest.json", manifestJson("dot")}, {"main.js", "x"}, {"manifest.json.", "y"}});
    CHECK(installRefused(store, g_dir / "dot.zip", "may not hold"));
    writeZip(g_dir / "dev.zip", {{"manifest.json", manifestJson("dev")}, {"main.js", "x"}, {"lib/nul.txt", "y"}});
    CHECK(installRefused(store, g_dir / "dev.zip", "may not hold"));
    writeFile(g_dir / "notzip.zip", "hello, not a zip");
    CHECK(installRefused(store, g_dir / "notzip.zip", "ZIP"));
    CHECK(installRefused(store, g_dir / "missing-folder", "no such"));
#ifndef _WIN32
    {
        const fs::path linked = g_dir / "src-link";
        writeFile(linked / "manifest.json", manifestJson("linked"));
        writeFile(linked / "main.js", "x");
        fs::create_symlink("/etc/passwd", linked / "passwd");
        CHECK(installRefused(store, linked, "link"));
    }
#endif
    CHECK(!fs::exists(root / "slip") && !fs::exists(root / "abs") && !fs::exists(root / "linked"));
    bool staging = false;
    for (const auto& e : fs::directory_iterator(root)) staging |= e.path().filename().string().starts_with(".staging");
    CHECK(!staging);

    CHECK(store.remove("folder-plugin"));
    CHECK(!fs::exists(root / "folder-plugin"));
    CHECK(!store.get("folder-plugin"));
    CHECK(!store.remove("folder-plugin"));
}

// ---- runtime -----------------------------------------------------------------------------------------------------

struct Loaded {
    std::unique_ptr<Store> store;
    std::shared_ptr<Host> host;
    std::unique_ptr<Runtime> runtime;
};

static Loaded load(const std::string& id, const std::string& source, HostOptions options = {}, const fs::path& rootIn = {}) {
    const fs::path root = rootIn.empty() ? g_dir / "rt" : rootIn;
    const fs::path src = g_dir / ("src-" + id);
    writeFile(src / "manifest.json", manifestJson(id));
    writeFile(src / "main.js", source);
    Loaded l;
    l.store = std::make_unique<Store>(root);
    const Manifest m = l.store->install(src);
    l.host = std::make_shared<Host>(*l.store, m, nullptr, options);
    l.runtime = std::make_unique<Runtime>(l.host, l.store->entrySource(id));
    return l;
}

static PluginError::Kind failure(Runtime& rt, const std::string& method, json args = json::array(),
                                 std::chrono::milliseconds limit = std::chrono::seconds(10), std::string* what = nullptr) {
    try {
        rt.call(method, args, limit);
    } catch (const PluginError& e) {
        if (what) *what = e.what();
        return e.kind;
    }
    return static_cast<PluginError::Kind>(-1);
}

static void testRuntime() {
    std::printf("runtime\n");
    {
        Loaded l = load("basic", R"JS(
let calls = 0;
export default {
  init() { calls++; return { ok: true, calls }; },
  async getStatus() { await null; return { authenticated: false, calls }; },
  add(a, b) { return a + b; },
  echo(x) { return x; },
  nothing() {},
  boom() { throw new Error("broken on purpose"); },
  async reject() { throw new TypeError("rejected on purpose"); },
  forever() { return new Promise(() => {}); },
  spin() { for (;;) {} },
  async spinLater() { await null; for (;;) {} },
  hog() { const a = []; for (;;) a.push(new Array(100000).fill(1)); },
  bigint() { return 10n; },
  globals() { return { std: typeof std, os: typeof os, require: typeof require, n: typeof n, fetch: typeof fetch }; },
  tamper() { try { host.log = null; } catch (e) {} try { globalThis.host = 1; } catch (e) {} return typeof host.log; },
  calls() { return calls; },
};
)JS");
        Runtime& rt = *l.runtime;
        CHECK(rt.call("init") == json({{"ok", true}, {"calls", 1}}));
        CHECK(rt.call("getStatus") == json({{"authenticated", false}, {"calls", 1}}));
        CHECK(rt.call("add", json::array({2, 3})) == 5);
        const json deep = {{"a", {1, 2, {{"b", nullptr}}}}, {"s", "ünïcödé"}};
        CHECK(rt.call("echo", json::array({deep})) == deep);
        CHECK(rt.call("nothing").is_null());
        CHECK(rt.has("init") && !rt.has("logout"));
        std::string what;
        CHECK(failure(rt, "boom", json::array(), std::chrono::seconds(10), &what) == PluginError::Kind::Script);
        CHECK(what.find("broken on purpose") != std::string::npos);
        CHECK(failure(rt, "reject", json::array(), std::chrono::seconds(10), &what) == PluginError::Kind::Script);
        CHECK(what.find("rejected on purpose") != std::string::npos);
        CHECK(failure(rt, "logout") == PluginError::Kind::Missing);
        CHECK(failure(rt, "forever") == PluginError::Kind::Script);
        CHECK(failure(rt, "bigint") == PluginError::Kind::Script);
        CHECK(rt.call("globals") == json({{"std", "undefined"}, {"os", "undefined"}, {"require", "undefined"},
                                          {"n", "undefined"}, {"fetch", "undefined"}}));
        CHECK(rt.call("tamper") == "function");
        CHECK(rt.call("calls") == 1);

        // Deadlines: the script stops, and the module is loaded afresh (its globals start over).
        auto t0 = std::chrono::steady_clock::now();
        CHECK(failure(rt, "spin", json::array(), std::chrono::milliseconds(300)) == PluginError::Kind::Timeout);
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5));
        CHECK(!rt.loaded());
        CHECK(rt.call("calls") == 0);
        CHECK(failure(rt, "spinLater", json::array(), std::chrono::milliseconds(300)) == PluginError::Kind::Timeout);

        // cancel() from another thread.
        std::thread canceller([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            rt.cancel();
        });
        t0 = std::chrono::steady_clock::now();
        CHECK(failure(rt, "spin", json::array(), std::chrono::seconds(30)) == PluginError::Kind::Cancelled);
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5));
        canceller.join();
        rt.cancel();   // none running: nothing happens
        CHECK(rt.call("add", json::array({1, 1})) == 2);

        // The memory cap.
        CHECK(failure(rt, "hog", json::array(), std::chrono::seconds(30), &what) == PluginError::Kind::Script);
        CHECK(what.find("out of memory") != std::string::npos);
        CHECK(!rt.loaded());
        CHECK(rt.call("add", json::array({1, 2})) == 3);
    }
    {
        Loaded l = load("named", "export function init() { return 'named'; }\nexport const version = 2;\n");
        CHECK(l.runtime->call("init") == "named");
    }
    {
        // library.pull: pullLibrary pages by cursor (null first, then each next_cursor until null), 2 min a page.
        CHECK(Runtime::limitFor("pullLibrary") == std::chrono::minutes(2));
        Loaded l = load("pager", R"JS(
const pages = { "": ["a", "p2"], "p2": ["b", "p3"], "p3": ["c", null] };
export default {
  async pullLibrary(options) {
    const [id, next] = pages[options.cursor === null ? "" : options.cursor];
    return { liked: [{ provider: "svc", external_id: id, title: "T" + id, artists: ["A"], album: null,
                       duration_ms: 1000, added_at_ms: 1 }],
             playlists: [], next_cursor: next, progress: { done: id.charCodeAt(0) - 96, total: 3, label: "Likes" } };
  },
};
)JS");
        std::vector<std::string> ids;
        json cursor = nullptr;
        for (int page = 0; page < 10; ++page) {
            const json r = l.runtime->call("pullLibrary", json::array({{{"cursor", cursor}}}));
            ids.push_back(r["liked"][0]["external_id"].get<std::string>());
            CHECK(r["progress"]["total"] == 3);
            cursor = r["next_cursor"];
            if (cursor.is_null()) break;
        }
        CHECK((ids == std::vector<std::string>{"a", "b", "c"}));
    }
    {
        Loaded l = load("syntax", "export default { init() { return ; ");
        std::string what;
        CHECK(failure(*l.runtime, "init", json::array(), std::chrono::seconds(10), &what) == PluginError::Kind::Load);
        CHECK(what.find("SyntaxError") != std::string::npos);
    }
    {
        Loaded l = load("imports", "import fs from 'os';\nexport default { init() { return 1; } };\n");
        std::string what;
        CHECK(failure(*l.runtime, "init", json::array(), std::chrono::seconds(10), &what) == PluginError::Kind::Load);
        CHECK(what.find("imports are not available") != std::string::npos);
    }
    {
        Loaded l = load("toplevel", "throw new Error('at load');\nexport default {};\n");
        CHECK(failure(*l.runtime, "init") == PluginError::Kind::Load);
    }
    {
        Loaded l = load("tla", "const v = await Promise.resolve(41);\nexport default { init() { return v + 1; } };\n");
        CHECK(l.runtime->call("init") == 42);
    }
}


// ---- settings form ---------------------------------------------------------------------------------------------

// The form as the settings page builds it: a copy of each setting (from a Manifest that is gone before the save, as
// the page's Info is) and what each control holds.
static std::vector<FormField> formFor(const fs::path& manifestFile) {
    std::vector<FormField> out;
    {
        const Manifest m = parseManifest(readFile(manifestFile));
        for (const auto& s : m.settings) {
            FormField f;
            f.setting = s;
            if (s.type == "boolean") f.on = s.defaultValue.is_boolean() && s.defaultValue.get<bool>();
            else if (s.type == "select") f.choice = s.defaultValue.is_string() ? s.defaultValue.get<std::string>() : std::string{};
            else f.text = std::string{};
            out.push_back(std::move(f));
        }
    }
    return out;
}

static FormField& field(std::vector<FormField>& form, const std::string& key) {
    for (auto& f : form)
        if (f.setting.key == key) return f;
    std::printf("  no field %s\n", key.c_str());
    std::abort();
}

static void testSettingsForm() {
    std::printf("form\n");
    const fs::path root = g_dir / "form-store";
    Store store(root);
    const fs::path src = g_dir / "form-src";
    json schema = json::array({
        {{"key", "url"}, {"type", "string"}, {"label", "Webhook URL"}, {"required", true}},
        {{"key", "label"}, {"type", "string"}, {"label", "Account name, a label long enough to wrap in the dialog"}},
        {{"key", "hash"}, {"type", "string"}, {"label", "sha256Hash: library (add/remove)"}, {"default", "abc123"}},
        {{"key", "payload"}, {"type", "select"}, {"options", {"full", "ids-only"}}, {"default", "full"}},
        {{"key", "region"}, {"label", "No type: a string"}},
        {{"key", "limit"}, {"type", "integer"}, {"default", 25}},
        {{"key", "verbose"}, {"type", "boolean"}, {"default", false}},
        {{"key", "token"}, {"type", "secret"}},
    });
    writeFile(src / "manifest.json", manifestJson("form-plugin", {{"settings_schema", schema}}));
    writeFile(src / "main.js", kEchoPlugin);
    store.install(src);
    const fs::path state = root / "form-plugin" / "state.json";
    auto saved = [&] { return json::parse(readFile(state))["settings"]; };
    auto save = [&](const std::vector<FormField>& form) {
        const FormValues v = formValues(form);
        CHECK(v.badNumber.empty());
        CHECK(!v.values.contains(""));
        try {
            store.setSettings("form-plugin", v.values);
            return true;
        } catch (const StorageError& e) {
            std::printf("  setSettings: %s\n", e.what());
            return false;
        }
    };

    // Untouched (every field at its default, the text fields empty): saves, and stores nothing but the choices.
    auto form = formFor(g_dir / "form-src" / "manifest.json");
    CHECK(save(form));
    json s = store.settings("form-plugin", true);
    CHECK(s["payload"] == "full" && s["hash"] == "abc123" && s["limit"] == 25 && s["verbose"] == false);
    CHECK(s["url"].is_null() && s["label"].is_null() && s["region"].is_null());
    CHECK(saved()["payload"] == "full" && !saved().contains("url") && !saved().contains("hash"));

    // Filled in: strings, the other option, a number, the switch, a secret.
    field(form, "url").text = "https://webhook.site/x";
    field(form, "label").text = "Me";
    field(form, "hash").text = "def456";
    field(form, "payload").choice = "ids-only";
    field(form, "region").text = "eu";
    field(form, "limit").text = "50";
    field(form, "verbose").on = true;
    field(form, "token").text = "s3cret";
    CHECK(save(form));
    json disk = saved();
    CHECK(disk["url"] == "https://webhook.site/x" && disk["label"] == "Me" && disk["hash"] == "def456");
    CHECK(disk["payload"] == "ids-only" && disk["region"] == "eu" && disk["limit"] == 50 && disk["verbose"] == true);
    CHECK(!disk.contains("token") && readFile(state).find("s3cret") == std::string::npos);
    CHECK(store.settings("form-plugin", true)["token"] == "s3cret");
    CHECK(store.missingSettings("form-plugin").empty());

    // Emptied again: back to the defaults (the stored values go); an empty secret keeps the stored one.
    auto again = formFor(g_dir / "form-src" / "manifest.json");
    field(again, "url").text = "https://webhook.site/y";
    field(again, "payload").choice = std::string{};
    CHECK(save(again));
    s = store.settings("form-plugin", true);
    CHECK(s["url"] == "https://webhook.site/y" && s["hash"] == "abc123" && s["label"].is_null() && s["payload"] == "full");
    CHECK(s["limit"] == 25 && s["token"] == "s3cret");
    disk = saved();
    CHECK(!disk.contains("hash") && !disk.contains("label") && !disk.contains("payload"));

    // Not a number: reported, nothing saved.
    field(again, "limit").text = "12x";
    const FormValues bad = formValues(again);
    CHECK(bad.badNumber == "limit");

    // A field without a key never reaches the store.
    std::vector<FormField> stray(1);
    stray[0].setting.type = "string";
    stray[0].text = "x";
    CHECK(formValues(stray).values.empty());
}

// ---- host --------------------------------------------------------------------------------------------------------

static void testHost() {
    std::printf("host\n");
    const fs::path root = g_dir / "hostroot";
    const std::string source = R"JS(
export default {
  init() {
    host.log("info", "starting", 1);
    host.log("warn", { code: 7 });
    console.log("from console", [1, 2]);
    console.error(new Error("shown with its stack"));
    host.log("plain message");
    return host.plugin;
  },
  save(v) { host.storage.set("state", v); host.storage.set("gone", 1); host.storage.remove("gone"); return host.storage.get("gone"); },
  read() { return host.storage.get("state"); },
  badSet() { host.storage.set("x", undefined); },
  badKey() { host.storage.set(5, 1); },
  settings() { return host.storage.getSettings(); },
  crypto() {
    const c = host.crypto;
    return {
      uuid: c.randomUUID(),
      sha: c.sha256Hex("abc"),
      hmac: c.hmacSha256Base64("Jefe", "what do ya want for nothing?"),
      b64: c.base64Encode("foobar"),
      back: c.base64Decode("Zm9vYmFy"),
      unicode: c.base64Decode(c.base64Encode("ünï")),
    };
  },
  badBase64() { return host.crypto.base64Decode("@@@"); },
  bytes() {
    const c = host.crypto;
    const raw = c.base64DecodeBytes("/w==");
    const key = c.base64DecodeBytes(c.base64Encode(new Uint8Array([0x0b, 0xff, 0x00])));
    return {
      isBytes: raw instanceof Uint8Array, first: raw[0],
      roundTrip: c.base64Encode(raw),
      buffer: c.base64Encode(new Uint8Array([1, 2, 3]).buffer),
      keyLength: key.length,
      hmac: c.hmacSha256Base64(key, "msg"),
      sha: c.sha256Hex(new Uint8Array([0x61, 0x62, 0x63])),
    };
  },
  notText() { return host.crypto.base64Decode("/w=="); },
  badKey() { host.storage.set("\uD800", 1); },
  afterBadKey() { host.storage.set("ok", 2); return host.storage.get("ok"); },
  secrets() {
    const st = host.storage;
    st.setSecret("refresh", "rt-0001-secret-value");
    st.setSecret("gone", "x");
    st.removeSecret("gone");
    st.setSecret("empty", "y");
    st.setSecret("empty", "");
    return [st.getSecret("refresh"), st.getSecret("gone"), st.getSecret("empty"), st.getSecret("never")];
  },
  badSecret() { host.storage.setSecret("k", 5); },
  readSecret() { return host.storage.getSecret("refresh"); },
};
)JS";
    {
        Loaded l = load("hosted", source, {}, root);
        Runtime& rt = *l.runtime;
        const json info = rt.call("init");
        CHECK(info["id"] == "hosted" && info["version"] == "1.0.0" && info["api_version"] == 1);
        const auto logs = l.host->logs().entries();
        CHECK(logs.size() == 5);
        if (logs.size() == 5) {
            CHECK(logs[0].level == "info" && logs[0].text == "starting 1");
            CHECK(logs[1].level == "warn" && logs[1].text == "{\"code\":7}");
            CHECK(logs[2].level == "info" && logs[2].text == "from console [1,2]");
            CHECK(logs[3].level == "error" && logs[3].text.find("shown with its stack") != std::string::npos);
            CHECK(logs[4].level == "info" && logs[4].text == "plain message");
        }
        CHECK(rt.call("save", json::array({{{"cursor", "abc"}, {"n", 5}}})).is_null());
        CHECK(rt.call("read") == json({{"cursor", "abc"}, {"n", 5}}));
        CHECK(failure(rt, "badSet") == PluginError::Kind::Script);
        CHECK(failure(rt, "badKey") == PluginError::Kind::Script);
        l.store->setSettings("hosted", {{"endpoint", "https://api.example.com"}, {"token", "tok"}});
        const json s = rt.call("settings");
        CHECK(s["endpoint"] == "https://api.example.com" && s["token"] == "tok" && s["mode"] == "safe");
        const json c = rt.call("crypto");
        CHECK(c["uuid"].get<std::string>().size() == 36);
        CHECK(c["sha"] == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        CHECK(c["hmac"] == crypto::base64Encode(crypto::hmacSha256("Jefe", "what do ya want for nothing?")));
        CHECK(c["b64"] == "Zm9vYmFy" && c["back"] == "foobar" && c["unicode"] == "ünï");
        CHECK(failure(rt, "badBase64") == PluginError::Kind::Script);
        const json b = rt.call("bytes");
        CHECK(b["isBytes"] == true && b["first"] == 255 && b["roundTrip"] == "/w==" && b["buffer"] == "AQID");
        CHECK(b["keyLength"] == 3);
        CHECK(b["hmac"] == crypto::base64Encode(crypto::hmacSha256(std::string("\x0b\xff\x00", 3), "msg")));
        CHECK(b["sha"] == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        std::string what;
        CHECK(failure(rt, "notText", json::array(), std::chrono::seconds(10), &what) == PluginError::Kind::Script);
        CHECK(what.find("base64DecodeBytes") != std::string::npos);
        CHECK(failure(rt, "badKey") == PluginError::Kind::Script);
        CHECK(rt.call("afterBadKey") == 2);   // one bad key breaks nothing after it
        CHECK(rt.call("secrets") == json::array({"rt-0001-secret-value", nullptr, nullptr, nullptr}));
        CHECK(failure(rt, "badSecret") == PluginError::Kind::Script);
        // Sealed on disk: neither secrets.json nor storage.json holds the text.
        std::ifstream sf(root / "hosted" / "secrets.json", std::ios::binary);
        const std::string onDisk((std::istreambuf_iterator<char>(sf)), std::istreambuf_iterator<char>());
        CHECK(!onDisk.empty() && onDisk.find("rt-0001") == std::string::npos && onDisk.find("refresh") != std::string::npos);
        std::ifstream kv(root / "hosted" / "storage.json", std::ios::binary);
        const std::string storageText((std::istreambuf_iterator<char>(kv)), std::istreambuf_iterator<char>());
        CHECK(storageText.find("rt-0001") == std::string::npos);
    }
    {
        // A new store and runtime over the same folder: the storage stayed.
        Store store(root);
        auto host = std::make_shared<Host>(store, store.get("hosted")->manifest, nullptr);
        Runtime rt(host, source);
        CHECK(rt.call("read") == json({{"cursor", "abc"}, {"n", 5}}));
        CHECK(rt.call("readSecret") == "rt-0001-secret-value");
    }
}

// ---- fetch against a local server --------------------------------------------------------------------------------

struct Request {
    std::string method, path, body;
    std::map<std::string, std::string> headers;   // lowercase names
};

class Server {
public:
    Server() {
        WSADATA w;
        WSAStartup(MAKEWORD(2, 2), &w);
        listen_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        bind(listen_, reinterpret_cast<sockaddr*>(&a), sizeof a);
        listen(listen_, 16);
        socklen_type len = sizeof a;
        getsockname(listen_, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
        thread_ = std::thread([this] { loop(); });
    }
    ~Server() {
        stop_ = true;
        closesocket(listen_);
        thread_.join();
    }
    int port = 0;
    std::atomic<int> requests{0};
    std::mutex hookMutex;
    std::string hookBody, hookSignature;   // the last POST to /hook*
    std::string url(const std::string& path, const std::string& host = "localhost") const {
        return "http://" + host + ":" + std::to_string(port) + path;
    }

private:
    void loop() {
        while (!stop_) {
            SOCKET c = accept(listen_, nullptr, nullptr);
            if (c == INVALID_SOCKET) break;
            setRecvTimeout(c, 5000);
            handle(c);
            closesocket(c);
        }
    }
    static std::string lower(std::string s) {
        for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return s;
    }
    void handle(SOCKET c) {
        std::string data;
        char buf[8192];
        size_t headEnd = std::string::npos;
        while (headEnd == std::string::npos) {
            const int n = recv(c, buf, sizeof buf, 0);
            if (n <= 0) return;
            data.append(buf, static_cast<size_t>(n));
            headEnd = data.find("\r\n\r\n");
        }
        Request r;
        const std::string head = data.substr(0, headEnd);
        size_t lineEnd = head.find("\r\n");
        const std::string first = head.substr(0, lineEnd);
        r.method = first.substr(0, first.find(' '));
        r.path = first.substr(first.find(' ') + 1);
        r.path = r.path.substr(0, r.path.find(' '));
        while (lineEnd != std::string::npos && lineEnd < head.size()) {
            const size_t next = head.find("\r\n", lineEnd + 2);
            const std::string line = head.substr(lineEnd + 2, (next == std::string::npos ? head.size() : next) - lineEnd - 2);
            if (const size_t colon = line.find(':'); colon != std::string::npos) {
                size_t v = colon + 1;
                while (v < line.size() && line[v] == ' ') ++v;
                r.headers[lower(line.substr(0, colon))] = line.substr(v);
            }
            lineEnd = next;
        }
        const size_t length = r.headers.count("content-length") ? std::stoul(r.headers["content-length"]) : 0;
        r.body = data.substr(headEnd + 4);
        while (r.body.size() < length) {
            const int n = recv(c, buf, sizeof buf, 0);
            if (n <= 0) break;
            r.body.append(buf, static_cast<size_t>(n));
        }
        ++requests;
        respond(c, r);
    }
    void send(SOCKET c, int status, const std::string& body, const std::vector<std::string>& extra = {}) {
        std::string out = "HTTP/1.1 " + std::to_string(status) + " X\r\nContent-Length: " + std::to_string(body.size()) +
                          "\r\nConnection: close\r\n";
        for (const auto& h : extra) out += h + "\r\n";
        out += "\r\n" + body;
        ::send(c, out.data(), static_cast<int>(out.size()), 0);
    }
    void respond(SOCKET c, Request& r) {
        const std::string self = "http://localhost:" + std::to_string(port);
        if (r.path == "/ok") return send(c, 200, "{\"ok\":true}", {"Content-Type: application/json", "X-Test: 1", "X-Test: 2"});
        if (r.path == "/echo") {
            const json j = {{"method", r.method},
                            {"body", r.body},
                            {"type", r.headers.count("content-type") ? r.headers["content-type"] : ""},
                            {"auth", r.headers.count("authorization") ? r.headers["authorization"] : ""},
                            {"agent", r.headers.count("user-agent") ? r.headers["user-agent"] : ""},
                            {"custom", r.headers.count("x-custom") ? r.headers["x-custom"] : ""}};
            return send(c, 200, j.dump(), {"Content-Type: application/json"});
        }
        if (r.path.rfind("/hook", 0) == 0) {   // the sample webhook plugin's target
            {
                std::lock_guard lock(hookMutex);
                hookBody = r.body;
                hookSignature = r.headers.count("x-signature") ? r.headers["x-signature"] : "";
            }
            if (r.path == "/hook-busy") return send(c, 503, "busy", {"Retry-After: 7"});
            if (r.path == "/hook-bad") return send(c, 400, "bad batch");
            return send(c, 200, R"({"ids":[{"entity":"track","local_id":"t1","external_id":"remote-1"}]})",
                        {"Content-Type: application/json"});
        }
        if (r.path == "/missing") return send(c, 404, "nope", {"Content-Type: text/plain"});
        if (r.path == "/big") return send(c, 200, std::string(5000, 'b'));
        if (r.path == "/redirect-same") return send(c, 302, "", {"Location: /ok"});
        if (r.path == "/redirect-out") return send(c, 302, "", {"Location: http://127.0.0.2:" + std::to_string(port) + "/ok"});
        if (r.path == "/redirect-303") return send(c, 303, "", {"Location: /echo"});
        if (r.path == "/redirect-307") return send(c, 307, "", {"Location: /echo"});
        if (r.path == "/redirect-cross") return send(c, 302, "", {"Location: http://127.0.0.1:" + std::to_string(port) + "/echo"});
        if (r.path == "/redirect-loop") return send(c, 302, "", {"Location: /redirect-loop"});
        if (r.path == "/hang") {   // a server that takes its time (the client gives up first)
            for (int i = 0; i < 40 && !stop_; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
            return send(c, 200, "late");
        }
        send(c, 500, "unknown path " + r.path);
    }
    SOCKET listen_ = INVALID_SOCKET;
    std::thread thread_;
    std::atomic<bool> stop_{false};
};

static void testFetch() {
    std::printf("fetch\n");
    Server server;
    const fs::path root = g_dir / "fetchroot";
    const fs::path src = g_dir / "src-fetcher";
    writeFile(src / "manifest.json",
              manifestJson("fetcher", {{"permissions", {{"allowed_domains", {"localhost", "127.0.0.1"}}}}}));
    writeFile(src / "main.js", R"JS(
export default {
  async get(url, opts) { const r = await host.http.fetch(Object.assign({ url }, opts || {})); return { status: r.status, ok: r.ok, url: r.url, headers: r.headers, body: r.text() }; },
  async json(url) { const r = await host.http.fetch(url); return r.json(); },
  async post(url, body, headers) { const r = await host.http.fetch({ url, method: "POST", body, headers }); return r.json(); },
  async postJson(url, json, headers) { const r = await host.http.fetch({ url, method: "POST", json, headers }); return r.json(); },
  async put64(url, b64) { const r = await host.http.fetch({ url, method: "PUT", body_base64: b64 }); return r.json(); },
  async raw(url) { const r = await host.http.fetch({ url, response_encoding: "base64" }); return r.body_base64; },
  async getBody(url) { try { await host.http.fetch({ url, body: "x" }); return "no error"; } catch (e) { return String(e.message); } },
  async caught(url) { try { await host.http.fetch(url); return "no error"; } catch (e) { return String(e.message); } },
};
)JS");
    Store store(root);
    const Manifest m = store.install(src);
    HostOptions options;
    options.allowLocal = true;
    options.maxResponseBytes = 1000;
    auto host = std::make_shared<Host>(store, m, nullptr, options);
    Runtime rt(host, store.entrySource("fetcher"));

    json r = rt.call("get", json::array({server.url("/ok")}));
    CHECK(r["status"] == 200 && r["ok"] == true && r["body"] == "{\"ok\":true}");
    CHECK(r["headers"]["x-test"] == "1, 2" && r["headers"]["content-type"] == "application/json");
    CHECK(r["url"] == server.url("/ok"));
    CHECK(rt.call("json", json::array({server.url("/ok")})) == json({{"ok", true}}));

    r = rt.call("get", json::array({server.url("/missing")}));
    CHECK(r["status"] == 404 && r["ok"] == false && r["body"] == "nope");

    r = rt.call("post", json::array({server.url("/echo"), "hello", {{"Authorization", "Bearer abc"}, {"X-Custom", "v"}, {"User-Agent", "PluginUA/1"}}}));
    CHECK(r["method"] == "POST" && r["body"] == "hello" && r["auth"] == "Bearer abc" && r["custom"] == "v");
    CHECK(r["type"] == "text/plain;charset=UTF-8" && r["agent"] == "PluginUA/1");
    r = rt.call("postJson", json::array({server.url("/echo"), {{"a", 1}}, json::object()}));
    CHECK(r["body"] == "{\"a\":1}" && r["type"] == "application/json");
    r = rt.call("put64", json::array({server.url("/echo"), crypto::base64Encode("bytes")}));
    CHECK(r["method"] == "PUT" && r["body"] == "bytes");
    CHECK(rt.call("raw", json::array({server.url("/ok")})) == crypto::base64Encode("{\"ok\":true}"));

    // Redirects.
    r = rt.call("get", json::array({server.url("/redirect-same")}));
    CHECK(r["status"] == 200 && r["body"] == "{\"ok\":true}" && r["url"] == server.url("/ok"));
    int before = server.requests;
    const std::string out = rt.call("caught", json::array({server.url("/redirect-out")}));
    CHECK(out.find("refused") != std::string::npos && out.find("127.0.0.2") != std::string::npos);
    CHECK(server.requests == before + 1);   // the refused hop never reached any server
    r = rt.call("post", json::array({server.url("/redirect-303"), "data", json::object()}));
    CHECK(r["method"] == "GET" && r["body"] == "");
    r = rt.call("post", json::array({server.url("/redirect-307"), "data", json::object()}));
    CHECK(r["method"] == "POST" && r["body"] == "data");
    r = rt.call("post", json::array({server.url("/redirect-cross"), "x", {{"Authorization", "Bearer abc"}}}));
    CHECK(r["auth"] == "" && r["method"] == "GET");   // another origin: no Authorization (302 to a POST: GET)
    CHECK(rt.call("caught", json::array({server.url("/redirect-loop")})).get<std::string>().find("too many redirects") != std::string::npos);

    CHECK(rt.call("caught", json::array({server.url("/echo")})).get<std::string>() == "no error");
    {
        const std::string getBody = rt.call("getBody", json::array({server.url("/echo")}));
        CHECK(getBody.find("no body") != std::string::npos);
        const json head = rt.call("get", json::array({server.url("/big"), {{"method", "HEAD"}}}));
        CHECK(head["status"] == 200 && head["body"] == "");   // over maxBytes, but a HEAD has no body
    }

    // Limits and refusals.
    CHECK(rt.call("caught", json::array({server.url("/big")})).get<std::string>().find("too large") != std::string::npos);
    before = server.requests;
    CHECK(rt.call("caught", json::array({"http://api.example.com/"})).get<std::string>().find("allowed_domains") != std::string::npos);
    {
        const std::string fileUrl = rt.call("caught", json::array({"file:///etc/passwd"}));
        CHECK(fileUrl.find("not an http(s) URL") != std::string::npos);
    }
    CHECK(rt.call("caught", json::array({server.url("/ok", "127.0.0.3")})).get<std::string>().find("allowed_domains") != std::string::npos);
    CHECK(server.requests == before);
    {
        // Without allowLocal: https only, and never this machine.
        HostOptions strict;
        auto strictHost = std::make_shared<Host>(store, m, nullptr, strict);
        Runtime strictRt(strictHost, store.entrySource("fetcher"));
        before = server.requests;
        CHECK(strictRt.call("caught", json::array({server.url("/ok")})).get<std::string>().find("only https") != std::string::npos);
        CHECK(strictRt.call("caught", json::array({"https://localhost:" + std::to_string(server.port) + "/ok"})).get<std::string>().find(
                  "local network") != std::string::npos);
        CHECK(server.requests == before);
    }

    // A fetch never outlives the call's deadline.
    {
        const auto t0 = std::chrono::steady_clock::now();
        std::string what;
        // Nothing listens on port 1: the fetch fails fast and the call still returns.
        try {
            rt.call("get", json::array({"http://localhost:1/never"}), std::chrono::milliseconds(1500));
        } catch (const PluginError& e) {
            what = e.what();
        }
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10));
    }

    // http::sendLimited directly: the 2xx-only accept check, a non-2xx body kept.
    {
        http::Limits limits;
        limits.maxBytes = 10000;
        limits.timeout = std::chrono::seconds(10);
        limits.accept = [](std::string_view type) { return type.starts_with("application/json"); };
        http::HttpRequest req;
        req.url = server.url("/missing");
        const auto resp = http::sendLimited(req, limits);
        CHECK(resp.statusCode == 404 && resp.body == "nope");
        req.url = server.url("/big");
        bool threw = false;
        try {
            http::sendLimited(req, limits);
        } catch (const std::runtime_error& e) {
            threw = std::string(e.what()).find("content type") != std::string::npos;
        }
        CHECK(threw);
    }

    // The address a connection actually reached (DNS rebinding): the name passed allowUrl, the address does not.
    {
        http::Limits limits;
        limits.maxBytes = 10000;
        limits.timeout = std::chrono::seconds(10);
        limits.allowUrl = [](const std::string&) { return true; };
        limits.allowAddress = [](const std::string& address) { return http::publicAddress(address); };
        http::HttpRequest req;
        req.method = "POST";
        req.url = server.url("/echo", "127.0.0.1");
        req.body = "secret";
        before = server.requests;
        std::string why;
        try {
            http::sendLimited(req, limits);
        } catch (const http::RefusedUrl& e) {
            why = e.what();
        } catch (const std::exception& e) {
            why = std::string("other: ") + e.what();
        }
        CHECK(why.find("127.0.0.1") != std::string::npos && why.find("local address") != std::string::npos);
        CHECK(server.requests == before);   // nothing was written to the connection
        limits.allowAddress = [](const std::string& address) { return address == "127.0.0.1"; };
        CHECK(http::sendLimited(req, limits).statusCode == 200);   // the same request with the address allowed
        CHECK(http::publicAddress("93.184.216.34") && http::publicAddress("2606:2800:220:1::1"));
        CHECK(!http::publicAddress("127.0.0.1") && !http::publicAddress("10.1.2.3") && !http::publicAddress("192.168.0.1"));
        CHECK(!http::publicAddress("::1") && !http::publicAddress("fe80::1") && !http::publicAddress("[fd00::1]"));
        CHECK(!http::publicAddress("example.com") && !http::publicAddress(""));
    }

    // A request whose server does not answer stops when its token fires (a POST too: no quitting rule for it).
    {
        http::Limits limits;
        limits.maxBytes = 10000;
        limits.timeout = std::chrono::seconds(30);
        http::HttpRequest req;
        req.method = "POST";
        req.url = server.url("/hang");
        req.body = "x";
        YoutubeExplode::CancellationTokenSource cts;
        std::thread canceller([&cts] {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            cts.cancel();
        });
        const auto t0 = std::chrono::steady_clock::now();
        bool cancelled = false;
        try {
            http::sendLimited(req, limits, cts.token());
        } catch (const YoutubeExplode::Exceptions::OperationCanceledException&) {
            cancelled = true;
        } catch (...) {
        }
        const auto took = std::chrono::steady_clock::now() - t0;
        canceller.join();
        CHECK(cancelled);
        CHECK(took < std::chrono::milliseconds(1800));
        std::this_thread::sleep_for(std::chrono::milliseconds(1800));   // the server finishes its slow answer
    }
}

// ---- webview -----------------------------------------------------------------------------------------------------

// The "UI thread" of the fake view: one worker running what is posted, in order.
class UiQueue {
public:
    UiQueue() : thread_([this] { run(); }) {}
    ~UiQueue() {
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }
    void post(std::function<void()> fn) {
        {
            std::lock_guard lock(mutex_);
            queue_.push_back(std::move(fn));
        }
        cv_.notify_all();
    }

private:
    void run() {
        std::unique_lock lock(mutex_);
        for (;;) {
            cv_.wait(lock, [&] { return stop_ || !queue_.empty(); });
            if (queue_.empty()) return;
            auto fn = std::move(queue_.front());
            queue_.pop_front();
            lock.unlock();
            fn();
            lock.lock();
        }
    }
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> queue_;
    bool stop_ = false;
    std::thread thread_;
};

// A platform view that does what each check tells it to (onOpen runs on the UI queue when the plugin opens one).
struct FakeWebView : WebViewBackend {
    std::function<void(std::shared_ptr<WebViewSession>)> onOpen;
    std::mutex mutex;
    std::optional<WebViewRequest> last;
    std::atomic<int> opens{0}, closes{0}, clears{0};
    fs::path clearedProfile;

    void open(std::shared_ptr<WebViewSession> s) override {
        ++opens;
        {
            std::lock_guard lock(mutex);
            last = s->request();
        }
        std::weak_ptr<WebViewSession> weak = s;
        s->setCloser([this, weak] {
            ++closes;
            if (auto s = weak.lock()) s->onClosed();
        });
        if (onOpen) onOpen(s);
    }
    void clearSession(const WebViewRequest& r, std::function<void(std::string)> done) override {
        ++clears;
        clearedProfile = r.profileDir;
        done("");
    }
};

static std::string bridgeMessage(const WebViewSession& s, const std::string& t, const std::string& v) {
    return json({{"n", s.request().nonce}, {"t", t}, {"v", v}}).dump();
}

static void testWebView() {
    std::printf("webview\n");
    const fs::path root = g_dir / "webviewroot";
    Store store(root);
    auto install = [&](const std::string& id, bool webview, const std::string& source) {
        const fs::path src = g_dir / ("src-" + id);
        writeFile(src / "manifest.json",
                  manifestJson(id, {{"permissions", {{"allowed_domains", {"localhost", "api.example.com", "*.example.org"}},
                                                     {"webview", webview}}}}));
        writeFile(src / "main.js", source);
        return store.install(src);
    };
    const std::string source = R"JS(
export default {
  kind() { return typeof host.webview; },
  async open(options) {
    try { return await host.webview.open(options); } catch (e) { return { code: e.code, message: e.message }; }
  },
  async clear() { try { await host.webview.clearSession(); return "ok"; } catch (e) { return e.code; } },
};
)JS";
    UiQueue ui;
    HostOptions options;
    options.allowLocal = true;
    options.postToUi = [&ui](std::function<void()> fn) { ui.post(std::move(fn)); };

    // No "webview": true: no host.webview at all.
    {
        const Manifest m = install("no-view", false, source);
        Runtime rt(std::make_shared<Host>(store, m, nullptr, options), store.entrySource("no-view"));
        CHECK(rt.call("kind") == "undefined");
    }

    const Manifest m = install("viewer", true, source);
    auto host = std::make_shared<Host>(store, m, nullptr, options);
    Runtime rt(host, store.entrySource("viewer"));
    CHECK(rt.call("kind") == "object");
    const std::string start = "https://api.example.com/login";
    auto open = [&](json o, std::chrono::milliseconds limit = std::chrono::seconds(20)) {
        return rt.call("open", json::array({o}), limit);
    };

    setWebViewBackend(nullptr);
    CHECK(open({{"url", start}})["code"] == "unsupported_platform");
    auto fake = std::make_shared<FakeWebView>();
    setWebViewBackend(fake);

    // The options' checks: nothing opens.
    CHECK(open(json::object())["code"] == "bad_options");
    CHECK(open({{"url", start}, {"viewport", {{"width", 50}, {"height", 800}}}})["code"] == "bad_options");
    CHECK(open({{"url", start}, {"visible", "yes"}})["code"] == "bad_options");
    CHECK(open({{"url", start}, {"user_agent", "a\nb"}})["code"] == "bad_options");
    {
        const json r = open({{"url", start}, {"preload_js", "let x = ;"}});
        CHECK(r["code"] == "bad_options" && r["message"].get<std::string>().find("preload_js") != std::string::npos);
    }
    CHECK(open({{"url", "https://evil.example.net/"}})["code"] == "url_not_allowed");
    CHECK(open({{"url", "https://example.org/"}})["code"] == "url_not_allowed");   // "*.example.org" is below it only
    CHECK(open({{"url", "file:///etc/passwd"}})["code"] == "url_not_allowed");
    CHECK(fake->opens == 0);

    // Messages, then resolve: the result, the messages, the page's URL; the view is closed once.
    fake->onOpen = [&](std::shared_ptr<WebViewSession> s) {
        std::thread([s, start] {
            CHECK(!s->onNavigation(start));
            s->onUrl(start);
            s->onBridgeMessage(bridgeMessage(*s, "message", "{\"step\":1}"), start, true);
            // Dropped: another nonce, a frame inside the page, a page not on allowed_domains, not JSON.
            s->onBridgeMessage(json({{"n", "forged"}, {"t", "resolve"}, {"v", "1"}}).dump(), start, true);
            s->onBridgeMessage(bridgeMessage(*s, "resolve", "2"), start, false);
            s->onBridgeMessage(bridgeMessage(*s, "resolve", "3"), "https://sso.other.net/x", true);
            s->onBridgeMessage("{", start, true);
            CHECK(!s->finished());
            s->onBridgeMessage(bridgeMessage(*s, "resolve", "{\"token\":\"abc\"}"), "", true);   // "": the view's URL
        }).detach();
    };
    {
        const json r = open({{"url", start},
                             {"visible", false},
                             {"user_agent", "Mozilla/5.0 (Linux; Android 14) Test"},
                             {"viewport", {{"width", 412}, {"height", 915}}},
                             {"preload_js", "window.__x = 1;"}});
        CHECK(r["closedBy"] == "resolve" && r["result"] == json({{"token", "abc"}}) && r["finalUrl"] == start);
        CHECK(r["messages"] == json::array({"{\"step\":1}"}));
        CHECK(fake->closes == 1);
        std::lock_guard lock(fake->mutex);
        const WebViewRequest& q = *fake->last;
        CHECK(q.pluginId == "viewer" && q.title == "Test viewer" && !q.options.visible);
        CHECK(q.options.userAgent == "Mozilla/5.0 (Linux; Android 14) Test");
        CHECK(q.options.viewportWidth == 412 && q.options.viewportHeight == 915);
        CHECK(q.options.timeout == WebViewOptions::kHiddenTimeout);
        CHECK(q.profileDir == root / "viewer" / "webview" && q.profileName == "shadetube-plugin:viewer");
        CHECK(q.nonce.size() == 32);
        CHECK(q.originRules() == std::vector<std::string>({"https://localhost", "http://localhost", "https://api.example.com",
                                                           "http://api.example.com", "https://*.example.org",
                                                           "http://*.example.org"}));
        CHECK(q.originAllowed("https://a.example.org/p") && !q.originAllowed("https://example.org/") &&
              !q.originAllowed("ftp://api.example.com/"));
        const std::string script = q.bridgeScript("window.post");
        CHECK(script.find(q.nonce) != std::string::npos && script.find("__shadetubeBridge") != std::string::npos);
        CHECK(script.find("window.__x = 1;") != std::string::npos && script.find("window.top !== window") != std::string::npos);
    }

    // A text that is not JSON comes back as the text.
    fake->onOpen = [](std::shared_ptr<WebViewSession> s) {
        s->onUrl("https://api.example.com/");
        s->onBridgeMessage(bridgeMessage(*s, "resolve", "plain text"), "https://api.example.com/", true);
    };
    CHECK(open({{"url", start}})["result"] == "plain text");

    // reject(): code "rejected" with the reason.
    fake->onOpen = [](std::shared_ptr<WebViewSession> s) {
        s->onBridgeMessage(bridgeMessage(*s, "reject", "no account"), "https://x.example.org/", true);
    };
    {
        const json r = open({{"url", start}});
        CHECK(r["code"] == "rejected" && r["message"].get<std::string>().find("no account") != std::string::npos);
    }

    // done_url_prefix: the navigation is stopped and ends the view; other schemes are stopped and the view goes on.
    fake->onOpen = [](std::shared_ptr<WebViewSession> s) {
        CHECK(s->onNavigation("intent://scan/#Intent;end"));
        CHECK(!s->onNavigation("https://accounts.other.net/sso"));   // another site: a sign-in may pass through it
        CHECK(!s->finished());
        CHECK(s->onNavigation("https://api.example.com/done?code=42"));
    };
    {
        const json r = open({{"url", start}, {"done_url_prefix", "https://api.example.com/done"}});
        CHECK(r["closedBy"] == "done_url" && r["finalUrl"] == "https://api.example.com/done?code=42" && r["result"].is_null());
    }

    // Closed by the user (a visible view).
    fake->onOpen = [](std::shared_ptr<WebViewSession> s) { s->onClosedByUser(); };
    CHECK(open({{"url", start}})["closedBy"] == "user");

    // A hidden view that never answers: timeout_ms, and the view is closed.
    fake->onOpen = nullptr;
    {
        const int closes = fake->closes;
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(open({{"url", start}, {"visible", false}, {"timeout_ms", 300}})["code"] == "timeout");
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5));
        CHECK(fake->closes == closes + 1);
    }
    // A visible one has no timeout of its own: the plugin call's limit ends it.
    {
        const auto t0 = std::chrono::steady_clock::now();
        json r;
        try {
            r = rt.call("open", json::array({{{"url", start}}}), std::chrono::milliseconds(600));
        } catch (const PluginError& e) {
            r = {{"code", e.kind == PluginError::Kind::Timeout ? "timeout" : "other"}};
        }
        CHECK(r["code"] == "timeout");   // the open's own error, or the call's when its interrupt comes first
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(8));
    }

    // The view goes away by itself (the app went to the background): webview_interrupted.
    fake->onOpen = [](std::shared_ptr<WebViewSession> s) { s->onClosed(); };
    CHECK(open({{"url", start}, {"visible", false}})["code"] == "webview_interrupted");
    // A hidden view's page that does not load ends it; a visible one shows its error page and goes on.
    fake->onOpen = [](std::shared_ptr<WebViewSession> s) { s->onLoadFailed("https://api.example.com/login", "no network"); };
    CHECK(open({{"url", start}, {"visible", false}})["code"] == "load_failed");
    fake->onOpen = [](std::shared_ptr<WebViewSession> s) {
        s->onLoadFailed("https://api.example.com/login", "no network");
        CHECK(!s->finished());
        s->onClosedByUser();
    };
    CHECK(open({{"url", start}})["closedBy"] == "user");
    // The backend throws: "failed".
    fake->onOpen = [](std::shared_ptr<WebViewSession>) { throw std::runtime_error("no window"); };
    CHECK(open({{"url", start}})["code"] == "failed");

    // One view at a time, and cancel() ends a waiting open.
    fake->onOpen = nullptr;
    {
        json first;
        bool cancelled = false;
        const int before = fake->opens;
        std::thread t([&] {
            try {
                first = open({{"url", start}});
            } catch (const PluginError& e) {
                cancelled = e.kind == PluginError::Kind::Cancelled;
            }
        });
        while (fake->opens == before) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        std::string busy;
        try {
            host->webviewOpen({{"url", start}}, YoutubeExplode::CancellationToken::none());
        } catch (const WebViewError& e) {
            busy = e.code;
        }
        CHECK(busy == "busy");
        rt.cancel();
        t.join();
        // The open ends with "cancelled", and the call itself with PluginError Cancelled (the interrupt handler).
        CHECK(cancelled || first.value("code", "") == "cancelled");
    }

    // clearSession: the plugin's own profile.
    {
        Runtime rt2(host, store.entrySource("viewer"));
        CHECK(rt2.call("clear") == "ok");
        CHECK(fake->clears == 1 && fake->clearedProfile == root / "viewer" / "webview");
    }
    setWebViewBackend(nullptr);
}

// ---- the sample plugin (examples/plugins/webhook-sync-sample) -------------------------------------------------------

static void testWebhookSample() {
    std::printf("webhook sample\n");
    Server server;
    const fs::path src = g_dir / "src-webhook";
    fs::create_directories(src);
    const fs::path sample = fs::path(ST_EXAMPLES_DIR) / "plugins" / "webhook-sync-sample";
    // The packaged manifest with this machine allowed and no window (no view in a test).
    json manifest = json::parse(readFile(sample / "manifest.json"));
    CHECK(parseManifest(manifest.dump()).id == "webhook-sync-sample");
    manifest["permissions"]["allowed_domains"].push_back("localhost");
    manifest["permissions"]["webview"] = false;
    writeFile(src / "manifest.json", manifest.dump());
    fs::copy_file(sample / "main.js", src / "main.js");
    Store store(g_dir / "webhookroot");
    const Manifest m = store.install(src);
    CHECK(store.missingSettings(m.id) == std::vector<std::string>{"url"});
    store.setSettings(m.id, {{"url", server.url("/hook")}});
    CHECK(store.missingSettings(m.id).empty());
    HostOptions options;
    options.allowLocal = true;
    auto host = std::make_shared<Host>(store, m, nullptr, options);
    Runtime rt(host, store.entrySource(m.id));
    rt.call("init");
    CHECK(store.storageGet(m.id, "loads") == 1);
    CHECK(rt.call("getStatus")["authenticated"] == false);
    rt.call("login");
    const auto key = store.secretGet(m.id, "signing_key");
    CHECK(key && key->size() == 36);
    const json status = rt.call("getStatus");
    CHECK(status["authenticated"] == true && status["accountLabel"] == "localhost:" + std::to_string(server.port));

    const json events = json::array({{{"event_id", "e1"}, {"seq", 1}, {"type", "track.like"}, {"timestamp_ms", 5}, {"payload", {{"x", 1}}}},
                                     {{"event_id", "e2"}, {"seq", 2}, {"type", "track.unlike"}, {"timestamp_ms", 6}, {"payload", json::object()}}});
    json r = rt.call("syncBatch", json::array({events}));
    CHECK(r["acked"] == json::array({"e1", "e2"}));
    CHECK(r["external_id_updates"] == json::array({{{"entity", "track"}, {"local_id", "t1"}, {"provider", "webhook"}, {"external_id", "remote-1"}}}));
    {
        std::lock_guard lock(server.hookMutex);
        const json sent = json::parse(server.hookBody);
        CHECK(sent["source"] == "shadetube" && sent["events"] == events);
        CHECK(server.hookSignature == crypto::base64Encode(crypto::hmacSha256(*key, server.hookBody)));
    }
    store.setSettings(m.id, {{"url", server.url("/hook-busy")}, {"batch_note", "ids-only"}});
    r = rt.call("syncBatch", json::array({events}));
    CHECK(r["retry"].size() == 2 && r["retry"][0]["retry_after_ms"] == 7000 && r["retry"][0]["reason"] == "HTTP 503");
    {
        std::lock_guard lock(server.hookMutex);
        CHECK(!json::parse(server.hookBody)["events"][0].contains("payload"));
    }
    store.setSettings(m.id, {{"url", server.url("/hook-bad")}});
    r = rt.call("syncBatch", json::array({events}));
    CHECK(r["failed"].size() == 2 && r["failed"][1]["id"] == "e2" && r["failed"][1]["reason"] == "HTTP 400: bad batch");
    rt.call("logout");
    CHECK(!store.secretGet(m.id, "signing_key"));
    r = rt.call("syncBatch", json::array({events}));
    CHECK(r["retry"].size() == 2 && r["retry"][0]["reason"] == "not signed in");
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    g_dir = fs::temp_directory_path() / ("st-plugins-test-" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir);
    SetEnvironmentVariableW(L"SHADETUBE_DATA_DIR", g_dir.c_str());   // before anything asks paths::appData()
    testCrypto();
    testManifest();
    testStore();
    testSettingsForm();
    testRuntime();
    testHost();
    testFetch();
    testWebView();
    testWebhookSample();
    fs::remove_all(g_dir, ec);
    if (g_failures) {
        std::printf("plugins_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("plugins_test: all passed\n");
    return 0;
}
