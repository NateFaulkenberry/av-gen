#pragma once

// A take's audio (ADR-3335): 24-bit PCM WAV with every input channel, becoming RF64 past 4 GB. The header has one
// fixed layout, so it can be rewritten in place while recording and repaired from the file's size after a crash.
// Only files this writer made are read back.

#include "core/error.hpp"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <span>
#include <vector>

namespace avgen::take {

inline constexpr std::uint64_t kWavDataOffset = 104;

struct FileCloser {
    void operator()(std::FILE* f) const {
        if (f != nullptr) {
            std::fclose(f);
        }
    }
};
using FilePtr = std::unique_ptr<std::FILE, FileCloser>;

class WavWriter {
public:
    [[nodiscard]] Result<void> open(const std::filesystem::path& path, std::uint32_t sampleRate,
                                    std::uint32_t channels);
    // Whole frames, interleaved. False once a write has failed.
    bool append(std::span<const float> interleaved);
    bool appendSilence(std::uint64_t frames);
    // Rewrites the header for what has been written and puts it all on disk.
    bool flush();
    void close() { file_.reset(); }
    [[nodiscard]] std::uint64_t frames() const { return frames_; }
    [[nodiscard]] std::uint64_t clipped() const { return clipped_; }

private:
    FilePtr file_;
    std::uint32_t sampleRate_ = 0;
    std::uint32_t channels_ = 0;
    std::uint64_t frames_ = 0;
    std::uint64_t clipped_ = 0;
    std::vector<std::uint8_t> bytes_;
};

class WavReader {
public:
    // The frame count is what the file holds, whatever an unflushed header says.
    [[nodiscard]] Result<void> open(const std::filesystem::path& path);
    // Reads up to out.size() / channels() frames from `frame`; returns the frames read.
    [[nodiscard]] std::size_t read(std::uint64_t frame, std::span<float> out);
    [[nodiscard]] std::uint32_t sampleRate() const { return sampleRate_; }
    [[nodiscard]] std::uint32_t channels() const { return channels_; }
    [[nodiscard]] std::uint64_t frames() const { return frames_; }

private:
    FilePtr file_;
    std::uint32_t sampleRate_ = 0;
    std::uint32_t channels_ = 0;
    std::uint64_t frames_ = 0;
    std::vector<std::uint8_t> bytes_;
};

// Cuts a half-written last frame and makes the header agree with the file. Returns the frames it holds.
[[nodiscard]] Result<std::uint64_t> repairWav(const std::filesystem::path& path);

// The 104 header bytes for `dataBytes` of audio (RF64 when the sizes do not fit in 32 bits).
[[nodiscard]] std::vector<std::uint8_t> wavHeader(std::uint32_t sampleRate, std::uint32_t channels,
                                                  std::uint64_t dataBytes);

} // namespace avgen::take
