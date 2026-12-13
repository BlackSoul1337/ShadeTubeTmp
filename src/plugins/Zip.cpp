#include "plugins/Zip.h"

#include "core/Inflate.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <stdexcept>

namespace st::plugins::zip {

namespace {

uint32_t rd16(const std::string& b, size_t at) {
    return static_cast<uint32_t>(static_cast<unsigned char>(b[at])) | static_cast<uint32_t>(static_cast<unsigned char>(b[at + 1])) << 8;
}
uint32_t rd32(const std::string& b, size_t at) { return rd16(b, at) | rd16(b, at + 2) << 16; }

std::string readAt(std::ifstream& f, uint64_t at, uint64_t n) {
    std::string buf(static_cast<size_t>(n), '\0');
    f.clear();
    f.seekg(static_cast<std::streamoff>(at));
    f.read(buf.data(), static_cast<std::streamsize>(n));
    if (static_cast<uint64_t>(f.gcount()) != n) throw std::runtime_error("truncated ZIP");
    return buf;
}

std::ifstream open(const std::filesystem::path& file) {
    std::ifstream f(file, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open the ZIP file");
    return f;
}

} // namespace

uint32_t crc32(const void* data, size_t size) {
    static const auto table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    const auto* p = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < size; ++i) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

std::vector<Entry> entries(const std::filesystem::path& file) {
    std::ifstream f = open(file);
    const uint64_t fileSize = std::filesystem::file_size(file);
    if (fileSize < 22) throw std::runtime_error("not a ZIP file");
    const uint64_t tailSize = std::min<uint64_t>(fileSize, 22 + 0xffff);
    const std::string tail = readAt(f, fileSize - tailSize, tailSize);
    size_t eocd = std::string::npos;
    for (size_t i = tail.size() - 22;; --i) {
        if (rd32(tail, i) == 0x06054b50) {
            eocd = i;
            break;
        }
        if (i == 0) break;
    }
    if (eocd == std::string::npos) throw std::runtime_error("not a ZIP file");
    const uint64_t count = rd16(tail, eocd + 10), cdSize = rd32(tail, eocd + 12), cdOffset = rd32(tail, eocd + 16);
    if (count == 0xffff || cdSize == 0xffffffff || cdOffset == 0xffffffff) throw std::runtime_error("ZIP64 is not supported");
    if (cdOffset + cdSize > fileSize) throw std::runtime_error("broken ZIP directory");
    const std::string cd = readAt(f, cdOffset, cdSize);
    std::vector<Entry> out;
    size_t p = 0;
    for (uint64_t i = 0; i < count; ++i) {
        if (p + 46 > cd.size() || rd32(cd, p) != 0x02014b50) throw std::runtime_error("broken ZIP directory");
        Entry e;
        e.flags = rd16(cd, p + 8);
        e.method = rd16(cd, p + 10);
        e.crc = rd32(cd, p + 16);
        e.compressed = rd32(cd, p + 20);
        e.size = rd32(cd, p + 24);
        const size_t nameLen = rd16(cd, p + 28), extraLen = rd16(cd, p + 30), commentLen = rd16(cd, p + 32);
        e.local = rd32(cd, p + 42);
        if (p + 46 + nameLen > cd.size()) throw std::runtime_error("broken ZIP directory");
        e.name = cd.substr(p + 46, nameLen);
        std::replace(e.name.begin(), e.name.end(), '\\', '/');   // PowerShell 5.1's Compress-Archive writes '\'
        out.push_back(std::move(e));
        p += 46 + nameLen + extraLen + commentLen;
    }
    return out;
}

std::string read(const std::filesystem::path& file, const Entry& e, uint64_t limit) {
    if (e.flags & 1) throw std::runtime_error("encrypted ZIP entries are not supported");
    if (e.size > limit || e.compressed > limit) throw std::runtime_error("a file in the ZIP is too large");
    std::ifstream f = open(file);
    const uint64_t fileSize = std::filesystem::file_size(file);
    if (e.local + 30 > fileSize) throw std::runtime_error("broken ZIP entry");
    const std::string header = readAt(f, e.local, 30);
    if (rd32(header, 0) != 0x04034b50) throw std::runtime_error("broken ZIP entry");
    const uint64_t start = e.local + 30 + rd16(header, 26) + rd16(header, 28);
    if (start + e.compressed > fileSize) throw std::runtime_error("broken ZIP entry");
    std::string raw = readAt(f, start, e.compressed);
    std::string content;
    if (e.method == 0) {
        if (e.compressed != e.size) throw std::runtime_error("broken ZIP entry");
        content = std::move(raw);
    } else if (e.method == 8) {
        content = inflateRaw(raw, static_cast<size_t>(e.size));
        if (content.size() != e.size) throw std::runtime_error("broken ZIP entry");
    } else {
        throw std::runtime_error("unsupported ZIP compression");
    }
    if (crc32(content.data(), content.size()) != e.crc) throw std::runtime_error("ZIP entry CRC mismatch");
    return content;
}

} // namespace st::plugins::zip
