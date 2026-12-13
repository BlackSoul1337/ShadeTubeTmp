#pragma once
// Hashes, HMAC, base64 and random bytes for modules that need them as values (the sync plugins' host.crypto,
// src/plugins/HostApi). Bytes in, bytes out: a std::string holds raw bytes, never text in a code page.
//
// Linux / Android / macOS: OpenSSL's libcrypto (already linked for core/Secret). Windows: CNG (bcrypt.dll). base64 is
// shared (Crypto.cpp). Any thread.
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace st::crypto {

std::string sha256(std::string_view data);                           // 32 raw bytes
std::string hmacSha256(std::string_view key, std::string_view data);   // 32 raw bytes (RFC 2104)
std::string hex(std::string_view bytes);                              // lowercase
std::string sha256Hex(std::string_view data);                         // hex(sha256(data))

// Standard base64 (RFC 4648 section 4) with '=' padding.
std::string base64Encode(std::string_view bytes);
// Standard or URL-safe alphabet, padding optional, whitespace skipped; nullopt for any other character or a length no
// encoder makes.
std::optional<std::string> base64Decode(std::string_view text);

// Bytes from the system's cryptographic generator (getrandom / BCryptGenRandom). Throws std::runtime_error when it
// fails (it does not in practice).
std::string randomBytes(size_t n);
// A random (version 4) UUID, lowercase: "xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx".
std::string uuidV4();

} // namespace st::crypto
