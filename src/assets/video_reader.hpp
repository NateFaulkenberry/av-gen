#pragma once

// Video decoding for display (the review viewer's clip player). The native backend is macOS AVFoundation
// (AVAssetReader), next to the writer in video_writer_apple.mm's family; platforms without it get a stub whose open
// fails, and the viewer says so instead of showing a black picture.
//
// A reader is sequential: `seek(n)` positions it so the next `readNext` returns frame n, and each `readNext` after
// that returns the next frame in presentation order, so playback pays one decode per frame and a step or a scrub pays
// one reposition. Frames are RGBA8, top-left origin, tightly packed, written into the caller's frame so its buffer is
// reused from frame to frame. Decoding is VideoToolbox's, in hardware where the machine has it. A reader belongs to one
// thread at a time.
//
// Frame numbers are the file's own: frame n is the n-th video sample in presentation order, shown at n / fps from the
// track's start. A constant frame rate is assumed (every clip this project writes has one); a variable-rate file reads
// fine and its `fps` is the average.

#include "audio/audio_file.hpp"
#include "core/error.hpp"

#include <atomic>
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
    // The frames that start a group of pictures (keyframes), ascending: a reposition decodes from the one at or before
    // its frame, so landing on one is the cheapest place to go.
    std::vector<std::uint64_t> keyframes;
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
    // The next frame in presentation order into `frame` (its `rgba` reused when the size matches); false at the end of
    // the file. With `dropDisposable`, frames no other frame refers to (most B-frames) are passed over without being
    // decoded, so the frame returned may be a later one (`frame.index` says which): how a reader behind the clock
    // catches up while still showing pictures.
    [[nodiscard]] virtual Result<bool> readNext(VideoFrame& frame, bool dropDisposable) = 0;
};

[[nodiscard]] Result<std::unique_ptr<VideoReader>> openVideoReader(const std::filesystem::path& file);

// Frame `index` alone: `seek` then `readNext`.
[[nodiscard]] Result<VideoFrame> readVideoFrame(VideoReader& reader, std::uint64_t index);

// What the clip player opens: a video file, or an image sequence named by any one of its frames (a PNG whose name ends in
// digits, like `frame_000042.png`): the frames of its folder with the same name and digit count, in order, shown at the
// frame rate the sequence's own `avgen-render.json` records (30 when it records none).
[[nodiscard]] Result<std::unique_ptr<VideoReader>> openClipReader(const std::filesystem::path& file);
// A PNG named like a frame of a sequence (a name ending in digits).
[[nodiscard]] bool isSequenceFrame(const std::filesystem::path& file);

// The first sound track of a video file, decoded whole, on the picture's timeline (ADR-3379): sample 0 is frame 0's
// moment, so a track that starts late has silence before it and what plays before the picture is dropped. Mono and stereo
// are kept; more channels are mixed to stereo. `cancel` set during the decode ends it with an error. Slow (the whole
// track): never on the UI thread.
[[nodiscard]] Result<audio::AudioFile> readClipAudio(const std::filesystem::path& file, const std::atomic<bool>& cancel);

// The video files the viewer can open: .mp4 and .mov (case does not matter).
[[nodiscard]] bool isVideoFile(const std::filesystem::path& file);

} // namespace avgen::assets
