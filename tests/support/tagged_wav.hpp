#pragma once

// A click-track WAV on disk, optionally tagged with a TBPM tempo, for tests that load a real file.

#include "support/synth.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <vector>

namespace avgen::testsupport {

using Bytes = std::vector<std::uint8_t>;

inline void beU32(Bytes& b, std::uint32_t v) {
    b.push_back(static_cast<std::uint8_t>(v >> 24));
    b.push_back(static_cast<std::uint8_t>(v >> 16));
    b.push_back(static_cast<std::uint8_t>(v >> 8));
    b.push_back(static_cast<std::uint8_t>(v));
}
inline void leU32(Bytes& b, std::uint32_t v) {
    b.push_back(static_cast<std::uint8_t>(v));
    b.push_back(static_cast<std::uint8_t>(v >> 8));
    b.push_back(static_cast<std::uint8_t>(v >> 16));
    b.push_back(static_cast<std::uint8_t>(v >> 24));
}
inline void leU16(Bytes& b, std::uint16_t v) {
    b.push_back(static_cast<std::uint8_t>(v));
    b.push_back(static_cast<std::uint8_t>(v >> 8));
}
inline void ascii(Bytes& b, std::string_view s) {
    b.insert(b.end(), s.begin(), s.end());
}
inline void syncsafe(Bytes& b, std::uint32_t v) {
    b.push_back(static_cast<std::uint8_t>((v >> 21) & 0x7Fu));
    b.push_back(static_cast<std::uint8_t>((v >> 14) & 0x7Fu));
    b.push_back(static_cast<std::uint8_t>((v >> 7) & 0x7Fu));
    b.push_back(static_cast<std::uint8_t>(v & 0x7Fu));
}

// An ID3v2.4 tag carrying one TBPM frame.
inline Bytes id3TbpmTag(std::string_view bpm) {
    Bytes body;
    body.push_back(0x03); // UTF-8
    ascii(body, bpm);
    body.push_back(0x00);

    Bytes frame;
    ascii(frame, "TBPM");
    syncsafe(frame, static_cast<std::uint32_t>(body.size()));
    frame.push_back(0);
    frame.push_back(0);
    frame.insert(frame.end(), body.begin(), body.end());

    Bytes tag;
    ascii(tag, "ID3");
    tag.push_back(4);
    tag.push_back(0);
    tag.push_back(0);
    syncsafe(tag, static_cast<std::uint32_t>(frame.size()));
    tag.insert(tag.end(), frame.begin(), frame.end());
    return tag;
}

// A real, decodable 16-bit PCM WAV of a click track at `bpm`, optionally carrying `tbpm` in an
// 'id3 ' chunk. Real audio matters here: the engine analyses whatever it loads, so a fixture of
// two silent frames would not exercise the seeding path at all.
inline std::filesystem::path writeClickWav(const std::filesystem::path& path, double bpm, double seconds,
                                    std::string_view tbpm) {
    constexpr std::uint32_t kRate = 44100;
    const auto frames = static_cast<std::size_t>(seconds * kRate);
    const std::vector<float> mono =
        avgen::testsupport::clickTrack(static_cast<float>(bpm), static_cast<float>(kRate), frames);

    Bytes pcm;
    pcm.reserve(mono.size() * 2);
    for (const float v : mono) {
        const auto s = static_cast<std::int16_t>(std::lround(std::clamp(v, -1.0f, 1.0f) * 32767.0f));
        leU16(pcm, static_cast<std::uint16_t>(s));
    }

    Bytes chunks;
    ascii(chunks, "fmt ");
    leU32(chunks, 16);
    leU16(chunks, 1); // PCM
    leU16(chunks, 1); // mono
    leU32(chunks, kRate);
    leU32(chunks, kRate * 2);
    leU16(chunks, 2);
    leU16(chunks, 16);
    if (!tbpm.empty()) {
        const Bytes tag = id3TbpmTag(tbpm);
        ascii(chunks, "id3 ");
        leU32(chunks, static_cast<std::uint32_t>(tag.size()));
        chunks.insert(chunks.end(), tag.begin(), tag.end());
        if (tag.size() % 2 != 0) {
            chunks.push_back(0);
        }
    }
    ascii(chunks, "data");
    leU32(chunks, static_cast<std::uint32_t>(pcm.size()));
    chunks.insert(chunks.end(), pcm.begin(), pcm.end());

    Bytes out;
    ascii(out, "RIFF");
    leU32(out, static_cast<std::uint32_t>(chunks.size() + 4));
    ascii(out, "WAVE");
    out.insert(out.end(), chunks.begin(), chunks.end());

    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(out.size()));
    return path;
}

} // namespace avgen::testsupport
