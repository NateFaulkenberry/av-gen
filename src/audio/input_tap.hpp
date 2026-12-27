#pragma once

// Every channel of the capture device as it arrives, before the input gain: what a take records (ADR-3335).

#include <cstdint>

namespace avgen::audio {

class InputTap {
public:
    virtual ~InputTap() = default;
    // Both run on the device's IO thread and must not allocate, lock, log or block. `lost` frames of input that the
    // device produced and nobody received came just before the block.
    virtual void tapPlanar(const float* const* channels, std::uint32_t channelCount, std::uint32_t frames,
                           std::uint32_t sampleRate, std::uint64_t lost) noexcept = 0;
    virtual void tapInterleaved(const float* samples, std::uint32_t channelCount, std::uint32_t frames,
                                std::uint32_t sampleRate) noexcept = 0;
};

} // namespace avgen::audio
