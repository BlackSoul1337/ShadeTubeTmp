#pragma once
// The ZIP reader for plugin packages (stored / deflate entries through the central directory; no ZIP64, no
// encryption). app/HistoryImport has its own for the history imports; this one is core-only, as src/plugins is.
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace st::plugins::zip {

struct Entry {
    std::string name;   // '/' separated
    uint32_t method = 0, flags = 0, crc = 0;
    uint64_t compressed = 0, size = 0, local = 0;
    bool directory() const { return !name.empty() && name.back() == '/'; }
};

// Both throw std::runtime_error on a broken / unsupported archive.
std::vector<Entry> entries(const std::filesystem::path& file);
// The whole entry, CRC-checked; at most `limit` bytes (larger: std::runtime_error).
std::string read(const std::filesystem::path& file, const Entry& entry, uint64_t limit);

uint32_t crc32(const void* data, size_t size);

} // namespace st::plugins::zip
