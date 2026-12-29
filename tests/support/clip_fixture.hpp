#pragma once

// A short test clip of solid colours, every frame different, for the video reader, the clip player and the viewer's
// real-input tests (ADR-2730). H.264 through the native writer; a colour comes back within a few levels.

#include "assets/video_writer.hpp"
#include "audio/audio_file.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <vector>

namespace avgen::testing {

// The RGB frame `i` is painted with: far apart for neighbouring frames, so a wrong frame is never within tolerance.
inline std::array<int, 3> clipColour(std::uint64_t i) {
    static constexpr std::array<std::array<int, 3>, 6> kColours{{{230, 30, 30}, {30, 200, 40}, {40, 60, 230},
                                                                  {230, 220, 40}, {30, 210, 220}, {220, 40, 210}}};
    return kColours[i % kColours.size()];
}

// A steady tone as a WAV (ADR-3379: a clip's sound track, muxed by `writeClip`).
inline bool writeTone(const std::filesystem::path& file, double seconds, std::uint32_t rate = 48000,
                      std::uint32_t channels = 2) {
    const auto frames = static_cast<std::size_t>(std::llround(seconds * rate));
    std::vector<float> samples(frames * channels);
    for (std::size_t f = 0; f < frames; ++f) {
        const auto v = static_cast<float>(0.5 * std::sin(6.283185307179586 * 440.0 * static_cast<double>(f) / rate));
        for (std::uint32_t c = 0; c < channels; ++c) {
            samples[f * channels + c] = v;
        }
    }
    return audio::AudioFile::fromInterleaved(std::move(samples), channels, rate).writeWav(file).has_value();
}

// `sound`: a sound track to mux (cut at the picture's end); `soundOffset`: where in it frame 0 lies (negative: the track
// starts that long after the picture). `codec`: "prores422" (a .mov) keeps the sound as PCM at its own rate.
inline bool writeClip(const std::filesystem::path& file, std::uint32_t width, std::uint32_t height, std::size_t frames,
                      double fps, const std::filesystem::path& sound = {}, double soundOffset = 0.0,
                      const std::string& codec = "h264") {
    assets::VideoSettings s;
    s.width = width;
    s.height = height;
    s.fps = fps;
    s.codec = codec;
    s.audio = sound;
    s.audioOffsetSeconds = soundOffset;
    s.backend = "native";
    s.quality = 100;
    std::filesystem::remove(file);
    auto writer = assets::openVideoWriter(file, s);
    if (!writer) {
        return false;
    }
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(width) * height * 4);
    for (std::size_t f = 0; f < frames; ++f) {
        const auto c = clipColour(f);
        for (std::size_t i = 0; i < rgba.size(); i += 4) {
            rgba[i] = static_cast<std::uint8_t>(c[0]);
            rgba[i + 1] = static_cast<std::uint8_t>(c[1]);
            rgba[i + 2] = static_cast<std::uint8_t>(c[2]);
            rgba[i + 3] = 255;
        }
        if (!(*writer)->writeFrame(rgba)) {
            return false;
        }
    }
    return (*writer)->finish().has_value();
}

// Whether an RGBA pixel is frame `i`'s colour, within `tolerance` per channel.
inline bool isClipColour(const std::uint8_t* px, std::uint64_t i, int tolerance = 28) {
    const auto c = clipColour(i);
    for (int k = 0; k < 3; ++k) {
        if (std::abs(static_cast<int>(px[k]) - c[k]) > tolerance) {
            return false;
        }
    }
    return true;
}

} // namespace avgen::testing
