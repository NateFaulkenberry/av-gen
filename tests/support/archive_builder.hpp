#pragma once

// Builds archives byte by byte for the unpacker's tests (ADR-3088): zip (stored or deflated), ustar tar, and gzip of
// any bytes. Hostile entries -- absolute paths, `..`, links, devices, bombs -- are made here at test time, so no binary
// fixture is ever committed. zlib is the system's (the SDK ships its header and .tbd).

#include <zlib.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <string>
#include <vector>

namespace avgen::test {

struct ArchiveEntry {
    std::string name;
    std::string data;          // a file's bytes, or a link's target
    char type = '0';           // tar typeflag: '0' file, '1' hard link, '2' symlink, '3' char device, '5' folder, '6' FIFO
    unsigned mode = 0644;      // permission bits (an executable bit tests that it is stripped)
    bool deflate = false;      // zip only: deflate instead of store
    bool encrypted = false;    // zip only: the "encrypted" flag (bit 0), data left as it is
};

namespace detail {
inline void put16(std::string& s, std::uint32_t v) {
    s += static_cast<char>(v & 0xff);
    s += static_cast<char>((v >> 8) & 0xff);
}
inline void put32(std::string& s, std::uint32_t v) {
    put16(s, v & 0xffff);
    put16(s, v >> 16);
}
inline std::string rawDeflate(const std::string& in) {
    z_stream z{};
    deflateInit2(&z, 9, Z_DEFLATED, -15, 9, Z_DEFAULT_STRATEGY);
    std::string out(deflateBound(&z, static_cast<uLong>(in.size())) + 64, '\0');
    z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    z.avail_in = static_cast<uInt>(in.size());
    z.next_out = reinterpret_cast<Bytef*>(out.data());
    z.avail_out = static_cast<uInt>(out.size());
    deflate(&z, Z_FINISH);
    out.resize(z.total_out);
    deflateEnd(&z);
    return out;
}
} // namespace detail

// A zip. Folders are entries whose name ends in '/'; type '2' is a Unix symlink (made-by Unix, mode 0120777).
inline std::string makeZip(const std::vector<ArchiveEntry>& entries) {
    std::string body;
    std::string central;
    for (const ArchiveEntry& e : entries) {
        const std::uint32_t crc = static_cast<std::uint32_t>(
            crc32(0, reinterpret_cast<const Bytef*>(e.data.data()), static_cast<uInt>(e.data.size())));
        const std::string stored = e.deflate ? detail::rawDeflate(e.data) : e.data;
        const std::uint32_t method = e.deflate ? 8 : 0;
        const std::uint32_t flags = 0x0800 | (e.encrypted ? 1 : 0); // UTF-8 names
        const std::uint32_t offset = static_cast<std::uint32_t>(body.size());
        unsigned typeBits = e.type == '2' ? 0120000 : (e.type == '5' ? 0040000 : 0100000);
        const std::uint32_t external = (static_cast<std::uint32_t>(typeBits | (e.mode & 07777)) << 16);
        body += "PK\x03\x04";
        detail::put16(body, 20);
        detail::put16(body, flags);
        detail::put16(body, method);
        detail::put16(body, 0);
        detail::put16(body, 0x21);
        detail::put32(body, crc);
        detail::put32(body, static_cast<std::uint32_t>(stored.size()));
        detail::put32(body, static_cast<std::uint32_t>(e.data.size()));
        detail::put16(body, static_cast<std::uint32_t>(e.name.size()));
        detail::put16(body, 0);
        body += e.name;
        body += stored;
        central += "PK\x01\x02";
        detail::put16(central, 0x031E); // made by Unix
        detail::put16(central, 20);
        detail::put16(central, flags);
        detail::put16(central, method);
        detail::put16(central, 0);
        detail::put16(central, 0x21);
        detail::put32(central, crc);
        detail::put32(central, static_cast<std::uint32_t>(stored.size()));
        detail::put32(central, static_cast<std::uint32_t>(e.data.size()));
        detail::put16(central, static_cast<std::uint32_t>(e.name.size()));
        detail::put16(central, 0);
        detail::put16(central, 0);
        detail::put16(central, 0);
        detail::put16(central, 0);
        detail::put32(central, external);
        detail::put32(central, offset);
        central += e.name;
    }
    std::string out = body + central;
    out += "PK\x05\x06";
    detail::put16(out, 0);
    detail::put16(out, 0);
    detail::put16(out, static_cast<std::uint32_t>(entries.size()));
    detail::put16(out, static_cast<std::uint32_t>(entries.size()));
    detail::put32(out, static_cast<std::uint32_t>(central.size()));
    detail::put32(out, static_cast<std::uint32_t>(body.size()));
    detail::put16(out, 0);
    return out;
}

// A ustar tar (names up to 100 bytes).
inline std::string makeTar(const std::vector<ArchiveEntry>& entries) {
    std::string out;
    const auto octal = [](char* field, std::size_t width, std::uint64_t v) {
        std::snprintf(field, width, "%0*llo", static_cast<int>(width - 1), static_cast<unsigned long long>(v));
    };
    for (const ArchiveEntry& e : entries) {
        char h[512];
        std::memset(h, 0, sizeof h);
        std::memcpy(h, e.name.data(), std::min<std::size_t>(e.name.size(), 100));
        octal(h + 100, 8, e.mode & 07777);
        octal(h + 108, 8, 501);
        octal(h + 116, 8, 20);
        const bool hasData = e.type == '0';
        octal(h + 124, 12, hasData ? e.data.size() : 0);
        octal(h + 136, 12, 1700000000);
        std::memset(h + 148, ' ', 8);
        h[156] = e.type;
        if (e.type == '1' || e.type == '2') {
            std::memcpy(h + 157, e.data.data(), std::min<std::size_t>(e.data.size(), 100));
        }
        std::memcpy(h + 257, "ustar", 6);
        std::memcpy(h + 263, "00", 2);
        unsigned sum = 0;
        for (const char c : h) {
            sum += static_cast<unsigned char>(c);
        }
        std::snprintf(h + 148, 8, "%06o", sum);
        h[155] = ' ';
        out.append(h, sizeof h);
        if (hasData) {
            out += e.data;
            out.append((512 - e.data.size() % 512) % 512, '\0');
        }
    }
    out.append(1024, '\0');
    return out;
}

inline std::string gzip(const std::string& in) {
    z_stream z{};
    deflateInit2(&z, 9, Z_DEFLATED, 31, 9, Z_DEFAULT_STRATEGY);
    std::string out(deflateBound(&z, static_cast<uLong>(in.size())) + 64, '\0');
    z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    z.avail_in = static_cast<uInt>(in.size());
    z.next_out = reinterpret_cast<Bytef*>(out.data());
    z.avail_out = static_cast<uInt>(out.size());
    deflate(&z, Z_FINISH);
    out.resize(z.total_out);
    deflateEnd(&z);
    return out;
}

inline void writeBytes(const std::filesystem::path& file, const std::string& bytes) {
    std::filesystem::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << bytes;
}

} // namespace avgen::test
