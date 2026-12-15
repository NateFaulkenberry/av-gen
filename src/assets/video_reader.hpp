#pragma once

// Video decoding for display (the review viewer's clip player). The native backend is macOS AVFoundation
// (AVAssetReader), next to the writer in video_writer_apple.mm's family; platforms without it get a stub whose open
// fails, and the viewer says so instead of showing a black picture.
//
// A reader is sequential: `seek(n)` positions it so the next `readNext` returns frame n, and each `readNext` after
// that returns the next frame in presentation order, so playback pays one decode per frame and a step or a scrub pays
// one reposition. Frames are RGBA8, top-left origin, tightly packed. A reader belongs to one thread at a time.
//
// Frame numbers are the file's own: frame n is the n-th video sample in presentation order, shown at n / fps from the
// track's start. A constant frame rate is assumed (every clip this project writes has one); a variable-rate file reads
// fine and its `fps` is the average.

#include "core/error.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

namespace avgen::assets {

struct VideoStreamInfo {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint64_t frames = 0;
    double fps = 0.0;
    double durationSeconds = 0.0;
    bool hasAudio = false;
};

struct VideoFrame {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint64_t index = 0;
    std::vector<std::uint8_t> rgba;
};

class VideoReader {
public:
    virtual ~VideoReader() = default;
    [[nodiscard]] virtual const VideoStreamInfo& info() const = 0;
    // The next `readNext` returns frame `index` (clamped to the last frame). Cheap when it is already the next one.
    [[nodiscard]] virtual Result<void> seek(std::uint64_t index) = 0;
    // The next frame in presentation order; nothing at the end of the file.
    [[nodiscard]] virtual Result<std::optional<VideoFrame>> readNext() = 0;
};

[[nodiscard]] Result<std::unique_ptr<VideoReader>> openVideoReader(const std::filesystem::path& file);

// Frame `index` alone: `seek` then `readNext`.
[[nodiscard]] Result<VideoFrame> readVideoFrame(VideoReader& reader, std::uint64_t index);

// The video files the viewer can open: .mp4 and .mov (case does not matter).
[[nodiscard]] bool isVideoFile(const std::filesystem::path& file);

} // namespace avgen::assets
