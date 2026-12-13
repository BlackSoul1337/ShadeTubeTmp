// core/Crypto on Windows: CNG (bcrypt.dll).
#include "core/Crypto.h"

#include <windows.h>
#include <bcrypt.h>

#include <limits>
#include <stdexcept>

#pragma comment(lib, "bcrypt.lib")

namespace st::crypto {

namespace {

// A SHA-256 provider, opened once (thread-safe: CNG providers and their hash objects may be used from any thread).
BCRYPT_ALG_HANDLE provider(bool hmac) {
    static const BCRYPT_ALG_HANDLE plain = [] {
        BCRYPT_ALG_HANDLE h = nullptr;
        return BCryptOpenAlgorithmProvider(&h, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 ? h : nullptr;
    }();
    static const BCRYPT_ALG_HANDLE keyed = [] {
        BCRYPT_ALG_HANDLE h = nullptr;
        return BCryptOpenAlgorithmProvider(&h, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) >= 0 ? h : nullptr;
    }();
    return hmac ? keyed : plain;
}

std::string digest(bool hmac, std::string_view key, std::string_view data) {
    BCRYPT_ALG_HANDLE alg = provider(hmac);
    if (!alg) throw std::runtime_error("SHA-256 unavailable");
    if (key.size() > std::numeric_limits<ULONG>::max() || data.size() > std::numeric_limits<ULONG>::max())
        throw std::runtime_error("input too long");
    BCRYPT_HASH_HANDLE h = nullptr;
    static unsigned char none = 0;
    if (BCryptCreateHash(alg, &h, nullptr, 0,
                         hmac ? (key.empty() ? &none : reinterpret_cast<PUCHAR>(const_cast<char*>(key.data()))) : nullptr,
                         hmac ? static_cast<ULONG>(key.size()) : 0, 0) < 0)
        throw std::runtime_error("SHA-256 failed");
    std::string out(32, '\0');
    const bool ok = BCryptHashData(h, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())), static_cast<ULONG>(data.size()), 0) >= 0 &&
                    BCryptFinishHash(h, reinterpret_cast<PUCHAR>(out.data()), 32, 0) >= 0;
    BCryptDestroyHash(h);
    if (!ok) throw std::runtime_error("SHA-256 failed");
    return out;
}

} // namespace

std::string sha256(std::string_view data) { return digest(false, {}, data); }

std::string hmacSha256(std::string_view key, std::string_view data) { return digest(true, key, data); }

std::string randomBytes(size_t n) {
    std::string out(n, '\0');
    if (n > std::numeric_limits<ULONG>::max() ||
        (n && BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(out.data()), static_cast<ULONG>(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0))
        throw std::runtime_error("no random bytes");
    return out;
}

} // namespace st::crypto
