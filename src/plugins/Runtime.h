#pragma once
// A sync plugin's script (docs/DEVELOPMENT.md 3.99): QuickJS-ng (external/quickjs-ng) running the plugin's ES module
// with the `host` object of plugins/Host, never on the UI thread.
//
// The entry module default-exports the plugin: { init, getStatus, login, logout, syncBatch, pullLibrary } (named exports
// work too).
// call() runs one of its methods with JSON arguments and waits for its result, a promise included; the result comes
// back as JSON (undefined = null). One call at a time per plugin; the caller's thread waits (the sync runner's worker),
// the script itself runs on a thread of its own with an 8 MB stack (as youtube/JsEngine does).
//
// Every call has a deadline (limitFor()), and cancel() stops the running one from any thread: QuickJS's interrupt
// handler ends the script, and a host.http.fetch under way is cancelled too (its timeout never goes past the call's
// deadline). After a timeout, a cancellation or running out of memory the script's state is not trusted: the module is
// loaded afresh on the next call (its host.storage stays).
//
// The script gets the language and `host` / `console` only: no std / os modules, no imports (one file), no timers.
// kMemoryLimit caps its heap.
#include "plugins/Host.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace st::plugins {

struct PluginError : std::runtime_error {
    enum class Kind {
        Load,        // the module does not load (syntax error, a throw at the top level, no exports)
        Missing,     // the plugin has no such method
        Script,      // the method threw / its promise was rejected
        Timeout,     // the deadline passed
        Cancelled,   // cancel()
    };
    Kind kind;
    PluginError(Kind k, const std::string& what) : std::runtime_error(what), kind(k) {}
};

class Runtime {
public:
    static constexpr size_t kMemoryLimit = size_t{64} << 20;

    Runtime(std::shared_ptr<Host> host, std::string source, std::string fileName = "main.js");
    ~Runtime();
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    // The default deadline of a contract method: syncBatch and pullLibrary (one page) 120 s, login 10 min (a person signs in), init / getStatus /
    // logout 15 s, anything else 30 s.
    static std::chrono::milliseconds limitFor(std::string_view method);

    // Throws PluginError. `args` is a JSON array (each element one argument).
    nlohmann::json call(std::string_view method, const nlohmann::json& args = nlohmann::json::array());
    nlohmann::json call(std::string_view method, const nlohmann::json& args, std::chrono::milliseconds limit);
    // Whether the module exports `method` (loads it; false when it does not load).
    bool has(std::string_view method);
    // Stops the running call (PluginError::Kind::Cancelled); no effect when none runs. Any thread.
    void cancel();

    Host& host() { return *host_; }
    bool loaded() const;   // tests

private:
    struct Impl;
    std::shared_ptr<Host> host_;
    std::unique_ptr<Impl> impl_;
};

} // namespace st::plugins
