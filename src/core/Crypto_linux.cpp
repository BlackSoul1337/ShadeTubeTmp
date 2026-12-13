// core/Crypto on Linux / Android / macOS: OpenSSL's libcrypto.
#include "core/Crypto.h"

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <limits>
#include <stdexcept>

namespace st::crypto {

std::string sha256(std::string_view data) {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (EVP_Digest(data.data(), data.size(), md, &len, EVP_sha256(), nullptr) != 1)
        throw std::runtime_error("SHA-256 failed");
    return std::string(reinterpret_cast<const char*>(md), len);
}

std::string hmacSha256(std::string_view key, std::string_view data) {
    if (key.size() > static_cast<size_t>(std::numeric_limits<int>::max())) throw std::runtime_error("HMAC key too long");
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    static const unsigned char kNone = 0;   // HMAC() takes no null key, even an empty one
    if (!HMAC(EVP_sha256(), key.empty() ? static_cast<const void*>(&kNone) : key.data(), static_cast<int>(key.size()),
              reinterpret_cast<const unsigned char*>(data.data()), data.size(), md, &len))
        throw std::runtime_error("HMAC-SHA256 failed");
    return std::string(reinterpret_cast<const char*>(md), len);
}

std::string randomBytes(size_t n) {
    std::string out(n, '\0');
    if (n > static_cast<size_t>(std::numeric_limits<int>::max()) ||
        (n && RAND_bytes(reinterpret_cast<unsigned char*>(out.data()), static_cast<int>(n)) != 1))
        throw std::runtime_error("no random bytes");
    return out;
}

} // namespace st::crypto
