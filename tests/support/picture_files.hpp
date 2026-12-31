#pragma once

// PNG files the engine's own writer does not make: with a colour profile, or 16 bits a channel.

#include "assets/image.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace avgen::testsupport {

using Bytes = std::vector<std::uint8_t>;

inline void put32(Bytes& out, std::uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        out.push_back(static_cast<std::uint8_t>(v >> shift));
    }
}

inline Bytes pngChunk(const std::string& type, const Bytes& data) {
    Bytes out;
    put32(out, static_cast<std::uint32_t>(data.size()));
    Bytes body(type.begin(), type.end());
    body.insert(body.end(), data.begin(), data.end());
    std::uint32_t crc = 0xFFFFFFFFu;
    for (const std::uint8_t b : body) {
        crc ^= b;
        for (int k = 0; k < 8; ++k) {
            crc = (crc & 1u) != 0u ? 0xEDB88320u ^ (crc >> 1) : crc >> 1;
        }
    }
    out.insert(out.end(), body.begin(), body.end());
    put32(out, ~crc);
    return out;
}

inline void writeBytes(const std::filesystem::path& file, const Bytes& bytes) {
    std::filesystem::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

// `rgba` as a PNG whose header names a colour profile, as an image app writes one.
inline void writePngWithProfile(const std::filesystem::path& file, std::uint32_t w, std::uint32_t h, const Bytes& rgba, const std::string& profile) {
    Bytes png = assets::encodePng(w, h, rgba).value();
    Bytes named(profile.begin(), profile.end());
    named.insert(named.end(), {0, 0, 0x78, 0x01, 0x03, 0x00, 0x00, 0x00, 0x00, 0x01}); // end of name, method, an empty stream
    const Bytes chunk = pngChunk("iCCP", named);
    png.insert(png.begin() + 33, chunk.begin(), chunk.end()); // after the signature and IHDR
    writeBytes(file, png);
}

// One colour, 16 bits a channel.
inline void writePng16(const std::filesystem::path& file, std::uint32_t w, std::uint32_t h, const std::uint16_t (&rgba)[4]) {
    Bytes raw;
    for (std::uint32_t y = 0; y < h; ++y) {
        raw.push_back(0);
        for (std::uint32_t x = 0; x < w; ++x) {
            for (const std::uint16_t c : rgba) {
                raw.push_back(static_cast<std::uint8_t>(c >> 8));
                raw.push_back(static_cast<std::uint8_t>(c));
            }
        }
    }
    const auto n = static_cast<std::uint16_t>(raw.size()); // one stored block: under 64 KB
    Bytes stream{0x78, 0x01, 0x01, static_cast<std::uint8_t>(n), static_cast<std::uint8_t>(n >> 8), static_cast<std::uint8_t>(~n),
                 static_cast<std::uint8_t>(static_cast<std::uint16_t>(~n) >> 8)};
    stream.insert(stream.end(), raw.begin(), raw.end());
    std::uint32_t a = 1;
    std::uint32_t b = 0;
    for (const std::uint8_t v : raw) {
        a = (a + v) % 65521;
        b = (b + a) % 65521;
    }
    put32(stream, (b << 16) | a);
    Bytes header;
    put32(header, w);
    put32(header, h);
    header.insert(header.end(), {16, 6, 0, 0, 0});
    Bytes png{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    for (const Bytes& chunk : {pngChunk("IHDR", header), pngChunk("IDAT", stream), pngChunk("IEND", {})}) {
        png.insert(png.end(), chunk.begin(), chunk.end());
    }
    writeBytes(file, png);
}

inline Bytes oneColour(std::uint32_t w, std::uint32_t h, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a = 255) {
    Bytes out;
    for (std::uint32_t i = 0; i < w * h; ++i) {
        out.insert(out.end(), {r, g, b, a});
    }
    return out;
}

} // namespace avgen::testsupport
