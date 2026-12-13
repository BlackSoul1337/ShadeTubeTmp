#include "plugins/Runtime.h"
#include "plugins/WebView.h"

#include "core/Crypto.h"
#include "core/Log.h"

#include <quickjs.h>

#include <functional>
#include <mutex>

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace st::plugins {

using nlohmann::json;
using Clock = std::chrono::steady_clock;

namespace {

constexpr size_t kThreadStack = size_t{8} << 20;
constexpr size_t kJsStack = size_t{6} << 20;   // QuickJS's own check, inside the thread's 8 MB
constexpr size_t kMaxErrorText = 2000;

// Runs `fn` on a new thread with an 8 MB stack and waits for it (youtube/JsEngine's pattern: QuickJS recurses deeply).
void runOnBigStack(const std::function<void()>& fn) {
    struct Job {
        const std::function<void()>* fn;
    } job{&fn};
#ifdef _WIN32
    auto entry = [](void* p) -> unsigned {
        (*static_cast<Job*>(p)->fn)();
        return 0;
    };
    const uintptr_t h = _beginthreadex(nullptr, static_cast<unsigned>(kThreadStack), entry, &job,
                                       STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!h) throw PluginError(PluginError::Kind::Load, "could not start the plugin's thread");
    WaitForSingleObject(reinterpret_cast<HANDLE>(h), INFINITE);
    CloseHandle(reinterpret_cast<HANDLE>(h));
#else
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, kThreadStack);
    pthread_t t;
    auto entry = [](void* p) -> void* {
        (*static_cast<Job*>(p)->fn)();
        return nullptr;
    };
    const int rc = pthread_create(&t, &attr, entry, &job);
    pthread_attr_destroy(&attr);
    if (rc != 0) throw PluginError(PluginError::Kind::Load, "could not start the plugin's thread");
    pthread_join(t, nullptr);
#endif
}

// `host` and `console`, built in the script over the native functions `n` (which the plugin never sees).
constexpr char kPrelude[] = R"JS((function (n) {
  "use strict";
  const freeze = Object.freeze;
  const text = (v) => {
    if (typeof v === "string") return v;
    if (v instanceof Error) return v.stack ? `${v.name}: ${v.message}\n${v.stack}` : `${v.name}: ${v.message}`;
    try { const s = JSON.stringify(v); return s === undefined ? String(v) : s; } catch (e) { return String(v); }
  };
  const key = (k) => {
    if (typeof k !== "string") throw new TypeError("host.storage: a key is a string");
    return k;
  };
  const response = (r) => {
    r.ok = r.status >= 200 && r.status < 300;
    r.text = () => r.body;
    r.json = () => JSON.parse(r.body);
    return r;
  };
  const info = JSON.parse(n.info());
  // A failed host call: an Error with the reason's code (host.webview: "timeout", "rejected"...).
  const failed = (r) => { const e = new Error(r.message); e.code = r.code; return e; };
  const call = (s) => { const r = JSON.parse(s); if (!r.ok) throw failed(r); return r.value; };
  const host = freeze({
    api_version: 1,
    plugin: freeze(info),
    log(level, ...rest) {
      if (rest.length === 0) n.log("info", text(level));
      else n.log(String(level), rest.map(text).join(" "));
    },
    storage: freeze({
      get(k) { const v = n.storageGet(key(k)); return v === undefined ? null : JSON.parse(v); },
      set(k, value) {
        const s = JSON.stringify(value);
        if (s === undefined) throw new TypeError("host.storage.set: the value is not JSON (use remove to delete a key)");
        n.storageSet(key(k), s);
      },
      remove(k) { n.storageRemove(key(k)); },
      getSettings() { return JSON.parse(n.settings()); },
      getSecret(k) { const v = n.secretGet(key(k)); return v === undefined ? null : v; },
      setSecret(k, value) {
        if (typeof value !== "string") throw new TypeError("host.storage.setSecret: a secret is a string");
        n.secretSet(key(k), value);
      },
      removeSecret(k) { n.secretRemove(key(k)); },
    }),
    http: freeze({
      fetch(request) {
        return new Promise((resolve) => {
          const r = typeof request === "string" ? { url: request } : request;
          resolve(response(JSON.parse(n.fetch(JSON.stringify(r === undefined ? null : r)))));
        });
      },
    }),
    webview: info.webview ? freeze({
      open(options) {
        return new Promise((resolve) => resolve(call(n.webviewOpen(JSON.stringify(options === undefined ? null : options)))));
      },
      clearSession() { return new Promise((resolve) => { call(n.webviewClear()); resolve(); }); },
    }) : undefined,
    crypto: freeze({
      randomUUID: () => n.uuid(),
      sha256Hex: (s) => n.sha256Hex(bytes(s)),
      hmacSha256Base64: (k, m) => n.hmac(bytes(k), bytes(m)),
      base64Encode: (s) => n.b64enc(bytes(s)),
      base64Decode: (s) => n.b64dec(String(s)),
      base64DecodeBytes: (s) => n.b64decBytes(String(s)),
    }),
  });
  // Strings are their UTF-8 bytes; an ArrayBuffer or a typed array / DataView is its raw bytes.
  const bytes = (v) => v instanceof ArrayBuffer ? new Uint8Array(v)
    : ArrayBuffer.isView(v) ? new Uint8Array(v.buffer, v.byteOffset, v.byteLength) : String(v);
  const say = (level) => (...args) => n.log(level, args.map(text).join(" "));
  const console = freeze({ log: say("info"), info: say("info"), debug: say("debug"), warn: say("warn"), error: say("error") });
  const fixed = { enumerable: false, writable: false, configurable: false };
  Object.defineProperty(globalThis, "host", { value: host, ...fixed });
  Object.defineProperty(globalThis, "console", { value: console, ...fixed });
}))JS";

std::string dump(const json& j) { return j.dump(-1, ' ', false, json::error_handler_t::replace); }

std::string cut(std::string s) {
    if (s.size() > kMaxErrorText) {
        s.resize(kMaxErrorText);
        s += "…";
    }
    return s;
}

// The text of the pending exception (an Error's name, message and stack).
std::string exceptionText(JSContext* ctx) {
    JSValue e = JS_GetException(ctx);
    std::string text;
    auto str = [&](JSValueConst v) {
        std::string out;
        if (const char* s = JS_ToCString(ctx, v)) {
            out = s;
            JS_FreeCString(ctx, s);
        }
        return out;
    };
    if (JS_IsError(e)) {
        text = str(e);   // "Name: message"
        JSValue stack = JS_GetPropertyStr(ctx, e, "stack");
        if (JS_IsString(stack)) {
            const std::string s = str(stack);
            if (!s.empty()) text += "\n" + s;
        }
        JS_FreeValue(ctx, stack);
    } else {
        text = str(e);
        if (text.empty()) text = "an exception without a message";
    }
    JS_FreeValue(ctx, e);
    while (!text.empty() && (text.back() == '\n' || text.back() == ' ')) text.pop_back();
    return cut(std::move(text));
}

JSValue newString(JSContext* ctx, const std::string& s) { return JS_NewStringLen(ctx, s.data(), s.size()); }

} // namespace

struct Runtime::Impl {
    Host* host;
    std::string source, fileName;

    std::mutex callMutex;   // one call at a time
    JSRuntime* rt = nullptr;
    JSContext* ctx = nullptr;
    JSValue plugin = JS_UNDEFINED;

    // The running call.
    std::mutex cancelMutex;
    std::shared_ptr<YoutubeExplode::CancellationTokenSource> cts;
    YoutubeExplode::CancellationToken ct;
    Clock::time_point deadline{};
    bool timedOut = false, cancelled = false;

    Impl(Host* h, std::string src, std::string name) : host(h), source(std::move(src)), fileName(std::move(name)) {}
    ~Impl() { unload(); }

    static int onInterrupt(JSContext*, void* opaque) {
        auto* self = static_cast<Impl*>(opaque);
        if (self->ct.isCancellationRequested()) return self->cancelled = true, 1;
        if (Clock::now() > self->deadline) return self->timedOut = true, 1;
        return 0;
    }

    static JSModuleDef* refuseImport(JSContext* ctx, const char* name, void*) {
        JS_ThrowPlainError(ctx, "import \"%s\": plugins are one file, imports are not available", name);
        return nullptr;
    }

    static Impl* of(JSContext* ctx) { return static_cast<Impl*>(JS_GetContextOpaque(ctx)); }

    void unload() {
        if (ctx) {
            JS_FreeValue(ctx, plugin);
            plugin = JS_UNDEFINED;
            JS_FreeContext(ctx);
            ctx = nullptr;
        }
        if (rt) {
            JS_FreeRuntime(rt);
            rt = nullptr;
        }
    }

    // The error for the pending exception: a timeout / cancellation when the interrupt handler stopped the script.
    PluginError error(PluginError::Kind kind, const std::string& what) {
        std::string text = exceptionText(ctx);
        if (cancelled) return PluginError(PluginError::Kind::Cancelled, what + ": cancelled");
        if (timedOut) return PluginError(PluginError::Kind::Timeout, what + ": took too long");
        return PluginError(kind, what + ": " + text);
    }

    // Waits for `v` when it is a promise (running the script's jobs); takes `v`, returns the settled value.
    JSValue settle(JSValue v, PluginError::Kind kind, const std::string& what) {
        if (JS_IsException(v)) throw error(kind, what);
        for (;;) {
            JSContext* jobCtx = nullptr;
            const int r = JS_ExecutePendingJob(rt, &jobCtx);
            if (r < 0) {
                JS_FreeValue(ctx, v);
                throw error(kind, what);
            }
            if (r == 0) break;
        }
        if (!JS_IsPromise(v)) return v;
        const JSPromiseStateEnum state = JS_PromiseState(ctx, v);
        if (state == JS_PROMISE_PENDING) {
            JS_FreeValue(ctx, v);
            if (cancelled || timedOut) throw error(kind, what);
            throw PluginError(kind, what + ": its promise never settles (it waits for something that is not there)");
        }
        JSValue result = JS_PromiseResult(ctx, v);
        JS_FreeValue(ctx, v);
        if (state == JS_PROMISE_REJECTED) {
            JS_Throw(ctx, result);   // exceptionText reads it as the pending exception
            throw error(kind, what);
        }
        return result;
    }

    void load() {
        if (ctx) return;
        rt = JS_NewRuntime();
        if (!rt) throw PluginError(PluginError::Kind::Load, "no QuickJS runtime");
        JS_SetMemoryLimit(rt, kMemoryLimit);
        JS_SetMaxStackSize(rt, kJsStack);
        JS_SetInterruptHandler(rt, &Impl::onInterrupt, this);
        JS_SetModuleLoaderFunc(rt, nullptr, &Impl::refuseImport, nullptr);
        ctx = JS_NewContext(rt);
        if (!ctx) {
            unload();
            throw PluginError(PluginError::Kind::Load, "no QuickJS context");
        }
        JS_SetContextOpaque(ctx, this);
        try {
            installHost();
            JSValue module = JS_Eval(ctx, source.c_str(), source.size(), fileName.c_str(),
                                     JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
            if (JS_IsException(module)) throw error(PluginError::Kind::Load, "the plugin does not load");
            auto* def = static_cast<JSModuleDef*>(JS_VALUE_GET_PTR(module));
            JS_FreeValue(ctx, settle(JS_EvalFunction(ctx, module), PluginError::Kind::Load, "the plugin does not load"));
            JSValue ns = JS_GetModuleNamespace(ctx, def);
            if (JS_IsException(ns)) throw error(PluginError::Kind::Load, "the plugin does not load");
            JSValue def0 = JS_GetPropertyStr(ctx, ns, "default");
            if (JS_IsObject(def0)) {
                plugin = def0;
                JS_FreeValue(ctx, ns);
            } else {
                JS_FreeValue(ctx, def0);
                plugin = ns;   // named exports
            }
        } catch (...) {
            unload();
            throw;
        }
    }

    void installHost() {
        JSValue n = JS_NewObject(ctx);
        auto add = [&](const char* name, JSCFunction* fn, int length) {
            JS_SetPropertyStr(ctx, n, name, JS_NewCFunction(ctx, fn, name, length));
        };
        add("info", &Impl::nInfo, 0);
        add("log", &Impl::nLog, 2);
        add("storageGet", &Impl::nStorageGet, 1);
        add("storageSet", &Impl::nStorageSet, 2);
        add("storageRemove", &Impl::nStorageRemove, 1);
        add("settings", &Impl::nSettings, 0);
        add("secretGet", &Impl::nSecretGet, 1);
        add("secretSet", &Impl::nSecretSet, 2);
        add("secretRemove", &Impl::nSecretRemove, 1);
        add("fetch", &Impl::nFetch, 1);
        add("webviewOpen", &Impl::nWebviewOpen, 1);
        add("webviewClear", &Impl::nWebviewClear, 0);
        add("uuid", &Impl::nUuid, 0);
        add("sha256Hex", &Impl::nSha256Hex, 1);
        add("hmac", &Impl::nHmac, 2);
        add("b64enc", &Impl::nB64Enc, 1);
        add("b64dec", &Impl::nB64Dec, 1);
        add("b64decBytes", &Impl::nB64DecBytes, 1);
        JSValue f = JS_Eval(ctx, kPrelude, sizeof kPrelude - 1, "<host>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(f)) {
            JS_FreeValue(ctx, n);
            throw error(PluginError::Kind::Load, "host API");
        }
        JSValue r = JS_Call(ctx, f, JS_UNDEFINED, 1, &n);
        JS_FreeValue(ctx, f);
        JS_FreeValue(ctx, n);
        if (JS_IsException(r)) throw error(PluginError::Kind::Load, "host API");
        JS_FreeValue(ctx, r);
    }

    // ---- the native functions (`n` in kPrelude) ----

    // A string's UTF-8 bytes, or a Uint8Array's bytes (the prelude turns every other byte holder into one).
    static bool bytesArg(JSContext* ctx, int argc, JSValueConst* argv, int i, std::string& out) {
        if (i < argc && JS_IsObject(argv[i])) {
            size_t len = 0;
            const uint8_t* p = JS_GetUint8Array(ctx, &len, argv[i]);
            if (!p) return false;
            out.assign(reinterpret_cast<const char*>(p), len);
            return true;
        }
        return arg(ctx, argc, argv, i, out);
    }
    static bool arg(JSContext* ctx, int argc, JSValueConst* argv, int i, std::string& out) {
        if (i >= argc) {
            out.clear();
            return true;
        }
        size_t len = 0;
        const char* s = JS_ToCStringLen(ctx, &len, argv[i]);
        if (!s) return false;
        out.assign(s, len);
        JS_FreeCString(ctx, s);
        return true;
    }

    // Runs `fn` and turns a C++ exception into a JavaScript Error.
    template <class Fn>
    static JSValue guarded(JSContext* ctx, Fn&& fn) {
        try {
            return fn();
        } catch (const std::exception& e) {
            return JS_ThrowPlainError(ctx, "%s", e.what());
        }
    }

    static JSValue nInfo(JSContext* ctx, JSValueConst, int, JSValueConst*) {
        return guarded(ctx, [&] {
            const Manifest& m = of(ctx)->host->manifest();
            return newString(ctx, dump({{"id", m.id}, {"name", m.name}, {"version", m.version}, {"api_version", m.apiVersion},
                                        {"webview", m.webview}}));
        });
    }
    static JSValue nLog(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        std::string level, text;
        if (!arg(ctx, argc, argv, 0, level) || !arg(ctx, argc, argv, 1, text)) return JS_EXCEPTION;
        return guarded(ctx, [&] {
            of(ctx)->host->log(level, text);
            return JS_UNDEFINED;
        });
    }
    static JSValue nStorageGet(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        std::string key;
        if (!arg(ctx, argc, argv, 0, key)) return JS_EXCEPTION;
        return guarded(ctx, [&] {
            const json v = of(ctx)->host->storageGet(key);
            return v.is_null() ? JS_UNDEFINED : newString(ctx, dump(v));
        });
    }
    static JSValue nStorageSet(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        std::string key, value;
        if (!arg(ctx, argc, argv, 0, key) || !arg(ctx, argc, argv, 1, value)) return JS_EXCEPTION;
        return guarded(ctx, [&] {
            of(ctx)->host->storageSet(key, json::parse(value));
            return JS_UNDEFINED;
        });
    }
    static JSValue nStorageRemove(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        std::string key;
        if (!arg(ctx, argc, argv, 0, key)) return JS_EXCEPTION;
        return guarded(ctx, [&] {
            of(ctx)->host->storageRemove(key);
            return JS_UNDEFINED;
        });
    }
    static JSValue nSettings(JSContext* ctx, JSValueConst, int, JSValueConst*) {
        return guarded(ctx, [&] { return newString(ctx, dump(of(ctx)->host->settings())); });
    }
    static JSValue nSecretGet(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        std::string key;
        if (!arg(ctx, argc, argv, 0, key)) return JS_EXCEPTION;
        return guarded(ctx, [&] {
            const auto v = of(ctx)->host->secretGet(key);
            return v ? newString(ctx, *v) : JS_UNDEFINED;
        });
    }
    static JSValue nSecretSet(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        std::string key, value;
        if (!arg(ctx, argc, argv, 0, key) || !arg(ctx, argc, argv, 1, value)) return JS_EXCEPTION;
        return guarded(ctx, [&] {
            of(ctx)->host->secretSet(key, value);
            return JS_UNDEFINED;
        });
    }
    static JSValue nSecretRemove(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        std::string key;
        if (!arg(ctx, argc, argv, 0, key)) return JS_EXCEPTION;
        return guarded(ctx, [&] {
            of(ctx)->host->secretRemove(key);
            return JS_UNDEFINED;
        });
    }
    static JSValue nFetch(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        std::string request;
        if (!arg(ctx, argc, argv, 0, request)) return JS_EXCEPTION;
        return guarded(ctx, [&] {
            Impl* self = of(ctx);
            json r;
            try {
                r = json::parse(request);
            } catch (const std::exception&) {
                throw HostError("http.fetch: the request is not an object");
            }
            return newString(ctx, dump(self->host->fetch(r, self->ct, self->deadline)));
        });
    }
    // host.webview: {ok: true, value} or {ok: false, code, message} (the prelude throws an Error carrying the code).
    static std::string webviewFailure(const std::string& code, const std::string& message) {
        return dump({{"ok", false}, {"code", code}, {"message", message}});
    }
    static JSValue nWebviewOpen(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        std::string text;
        if (!arg(ctx, argc, argv, 0, text)) return JS_EXCEPTION;
        Impl* self = of(ctx);
        std::string out;
        try {
            json options;
            try {
                options = json::parse(text);
            } catch (const std::exception&) {
                throw WebViewError("bad_options", "webview.open: the options are not an object");
            }
            // A syntax error in preload_js would stop the whole document-start script, bridge and all, in the page;
            // say it here instead.
            if (options.is_object() && options.contains("preload_js") && options["preload_js"].is_string()) {
                const std::string body = "(function () {\n" + options["preload_js"].get<std::string>() + "\n})";
                JSValue f = JS_Eval(ctx, body.c_str(), body.size(), "preload_js", JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
                if (JS_IsException(f)) throw WebViewError("bad_options", "webview.open: preload_js: " + exceptionText(ctx));
                JS_FreeValue(ctx, f);
            }
            out = dump({{"ok", true}, {"value", self->host->webviewOpen(options, self->ct, self->deadline)}});
        } catch (const WebViewError& e) {
            out = webviewFailure(e.code, e.what());
        } catch (const std::exception& e) {
            out = webviewFailure("failed", std::string("webview: ") + e.what());
        }
        return newString(ctx, out);
    }
    static JSValue nWebviewClear(JSContext* ctx, JSValueConst, int, JSValueConst*) {
        Impl* self = of(ctx);
        std::string out;
        try {
            self->host->webviewClear(self->ct);
            out = dump({{"ok", true}, {"value", nullptr}});
        } catch (const WebViewError& e) {
            out = webviewFailure(e.code, e.what());
        } catch (const std::exception& e) {
            out = webviewFailure("failed", std::string("webview: ") + e.what());
        }
        return newString(ctx, out);
    }
    static JSValue nUuid(JSContext* ctx, JSValueConst, int, JSValueConst*) {
        return guarded(ctx, [&] { return newString(ctx, crypto::uuidV4()); });
    }
    static JSValue nSha256Hex(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        std::string s;
        if (!bytesArg(ctx, argc, argv, 0, s)) return JS_EXCEPTION;
        return guarded(ctx, [&] { return newString(ctx, crypto::sha256Hex(s)); });
    }
    static JSValue nHmac(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        std::string key, message;
        if (!bytesArg(ctx, argc, argv, 0, key) || !bytesArg(ctx, argc, argv, 1, message)) return JS_EXCEPTION;
        return guarded(ctx, [&] { return newString(ctx, crypto::base64Encode(crypto::hmacSha256(key, message))); });
    }
    static JSValue nB64Enc(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        std::string s;
        if (!bytesArg(ctx, argc, argv, 0, s)) return JS_EXCEPTION;
        return guarded(ctx, [&] { return newString(ctx, crypto::base64Encode(s)); });
    }
    static JSValue nB64Dec(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        std::string s;
        if (!arg(ctx, argc, argv, 0, s)) return JS_EXCEPTION;
        return guarded(ctx, [&] {
            const auto bytes = crypto::base64Decode(s);
            if (!bytes) throw HostError("crypto.base64Decode: not base64");
            if (!validUtf8(*bytes))
                throw HostError("crypto.base64Decode: the bytes are not UTF-8 text (base64DecodeBytes gives them)");
            return newString(ctx, *bytes);
        });
    }
    static JSValue nB64DecBytes(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        std::string s;
        if (!arg(ctx, argc, argv, 0, s)) return JS_EXCEPTION;
        return guarded(ctx, [&] {
            const auto bytes = crypto::base64Decode(s);
            if (!bytes) throw HostError("crypto.base64DecodeBytes: not base64");
            return JS_NewUint8ArrayCopy(ctx, reinterpret_cast<const uint8_t*>(bytes->data()), bytes->size());
        });
    }

    // On the big-stack thread.
    json run(std::string_view method, const json& args) {
        load();
        JS_UpdateStackTop(rt);
        const std::string name(method);
        JSValue fn = JS_GetPropertyStr(ctx, plugin, name.c_str());
        if (JS_IsException(fn)) throw error(PluginError::Kind::Script, name);
        if (!JS_IsFunction(ctx, fn)) {
            JS_FreeValue(ctx, fn);
            throw PluginError(PluginError::Kind::Missing, "the plugin has no " + name + "()");
        }
        std::vector<JSValue> argv;
        argv.reserve(args.size());
        bool ok = true;
        for (const json& a : args) {
            const std::string text = dump(a);
            JSValue v = JS_ParseJSON(ctx, text.c_str(), text.size(), "<arguments>");
            if (JS_IsException(v)) {
                ok = false;
                break;
            }
            argv.push_back(v);
        }
        JSValue result = JS_EXCEPTION;
        if (ok) result = JS_Call(ctx, fn, plugin, static_cast<int>(argv.size()), argv.data());
        for (JSValue v : argv) JS_FreeValue(ctx, v);
        JS_FreeValue(ctx, fn);
        JSValue settled = settle(result, PluginError::Kind::Script, name + "()");
        if (JS_IsUndefined(settled) || JS_IsNull(settled)) {
            JS_FreeValue(ctx, settled);
            return nullptr;
        }
        JSValue text = JS_JSONStringify(ctx, settled, JS_UNDEFINED, JS_UNDEFINED);
        JS_FreeValue(ctx, settled);
        if (JS_IsException(text)) throw error(PluginError::Kind::Script, name + "(): its result is not JSON");
        std::string out;
        if (const char* s = JS_ToCString(ctx, text)) {
            out = s;
            JS_FreeCString(ctx, s);
        }
        JS_FreeValue(ctx, text);
        if (out.empty()) return nullptr;   // a function / symbol result
        return json::parse(out, nullptr, false);
    }
};

Runtime::Runtime(std::shared_ptr<Host> host, std::string source, std::string fileName)
    : host_(std::move(host)), impl_(std::make_unique<Impl>(host_.get(), std::move(source), std::move(fileName))) {}

Runtime::~Runtime() {
    cancel();
    std::lock_guard lock(impl_->callMutex);
    // The context is freed on a big-stack thread too: freeing deep object graphs recurses.
    if (impl_->ctx) runOnBigStack([this] {
            JS_UpdateStackTop(impl_->rt);
            impl_->unload();
        });
}

std::chrono::milliseconds Runtime::limitFor(std::string_view method) {
    using namespace std::chrono_literals;
    if (method == "syncBatch" || method == "pullLibrary") return 120s;   // pullLibrary: per page
    if (method == "login") return 10min;
    if (method == "init" || method == "getStatus" || method == "logout") return 15s;
    return 30s;
}

json Runtime::call(std::string_view method, const json& args) { return call(method, args, limitFor(method)); }

json Runtime::call(std::string_view method, const json& args, std::chrono::milliseconds limit) {
    if (!args.is_array()) throw PluginError(PluginError::Kind::Script, "the arguments are not a list");
    std::lock_guard lock(impl_->callMutex);
    Impl& d = *impl_;
    {
        std::lock_guard c(d.cancelMutex);
        d.cts = std::make_shared<YoutubeExplode::CancellationTokenSource>();
        d.ct = d.cts->token();
    }
    d.deadline = Clock::now() + limit;
    d.timedOut = d.cancelled = false;
    json result;
    std::exception_ptr failure;
    runOnBigStack([&] {
        try {
            result = d.run(method, args);
        } catch (...) {
            failure = std::current_exception();
        }
        // A script stopped mid-way, or out of memory: its state is not trusted any more.
        bool reset = d.timedOut || d.cancelled;
        if (!reset && failure) {
            try {
                std::rethrow_exception(failure);
            } catch (const PluginError& e) {
                reset = std::string_view(e.what()).find("out of memory") != std::string_view::npos;
            } catch (...) {
            }
        }
        if (reset && d.ctx) {
            JS_UpdateStackTop(d.rt);
            d.unload();
        }
    });
    {
        std::lock_guard c(d.cancelMutex);
        d.cts.reset();
    }
    if (failure) std::rethrow_exception(failure);
    return result;
}

bool Runtime::has(std::string_view method) {
    std::lock_guard lock(impl_->callMutex);
    Impl& d = *impl_;
    bool found = false;
    d.deadline = Clock::now() + std::chrono::seconds(15);
    d.timedOut = d.cancelled = false;
    d.ct = {};
    runOnBigStack([&] {
        try {
            d.load();
            JS_UpdateStackTop(d.rt);
            JSValue fn = JS_GetPropertyStr(d.ctx, d.plugin, std::string(method).c_str());
            found = JS_IsFunction(d.ctx, fn);
            JS_FreeValue(d.ctx, fn);
        } catch (const std::exception& e) {
            ST_LOG_WARN("plugins", "{}: {}", d.host->manifest().id, e.what());
        }
    });
    return found;
}

void Runtime::cancel() {
    std::lock_guard c(impl_->cancelMutex);
    if (impl_->cts) impl_->cts->cancel();
}

bool Runtime::loaded() const { return impl_->ctx != nullptr; }

} // namespace st::plugins
