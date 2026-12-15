#pragma once

// The review viewer's clip player (ADR-2730): one video file, decoded off the UI thread, shown through one texture.
//
// THE PLAYHEAD is a frame number. `seek`, `step` and `play` move it; while playing, `pump(now)` advances it with the
// clock at the clip's own frame rate (frame = start frame + elapsed * fps, so a slow decode drops frames and never
// slows the clip), and stops it on the last frame. Everything the person sees is a frame the playhead names.
//
// THE WORKER owns the reader (assets::VideoReader). Standing still (scrubbing, stepping, paused) it decodes exactly the
// playhead's frame; playing, it decodes ahead of the clock into a short queue, so the UI thread only uploads. A jump
// bumps a generation: a frame decoded for an earlier one is dropped, never shown late.
//
// THE TEXTURE is one RGBA8 texture the size of the clip, made on the UI thread by `makeSink` once the file's size is
// known, and written in place by `pump` (one upload per new frame). The player is GPU-free: the sink is the seam.
// Audio is not played.
//
// UI thread: everything except the worker. `pump` once per frame.

#include "assets/video_reader.hpp"
#include "ui/kit/image_cache.hpp"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace avgen::ui::kit {

class ClipPlayer {
public:
    using SinkFactory = std::function<std::unique_ptr<TextureSink>()>;

    ClipPlayer(std::filesystem::path file, SinkFactory makeSink);
    ~ClipPlayer();
    ClipPlayer(const ClipPlayer&) = delete;
    ClipPlayer& operator=(const ClipPlayer&) = delete;

    // Once a frame, with a clock in seconds (any origin, never going back). Advances a playing playhead, takes a decoded
    // frame and uploads it.
    void pump(double now);

    // ---- the file --------------------------------------------------------------------------------------------------
    [[nodiscard]] const std::filesystem::path& file() const { return file_; }
    // Why the clip cannot be shown ("" when it can, or is still opening).
    [[nodiscard]] std::string error() const;
    // The file is open: its facts below are valid.
    [[nodiscard]] bool opened() const { return opened_; }
    [[nodiscard]] std::uint64_t frames() const { return info_.frames; }
    [[nodiscard]] double fps() const { return info_.fps; }
    [[nodiscard]] std::uint32_t width() const { return info_.width; }
    [[nodiscard]] std::uint32_t height() const { return info_.height; }
    [[nodiscard]] bool hasAudio() const { return info_.hasAudio; }
    [[nodiscard]] double durationSeconds() const { return info_.fps > 0.0 ? static_cast<double>(info_.frames) / info_.fps : 0.0; }

    // ---- the picture -----------------------------------------------------------------------------------------------
    [[nodiscard]] bool hasPicture() const { return hasPicture_; }
    [[nodiscard]] std::uint64_t texture() const { return texture_; }
    // The frame the texture holds (valid with `hasPicture`). Equal to `frame()` once the decode has caught up.
    [[nodiscard]] std::uint64_t shownFrame() const { return shown_; }

    // ---- the playhead ----------------------------------------------------------------------------------------------
    [[nodiscard]] std::uint64_t frame() const { return playhead_; }
    [[nodiscard]] double seconds() const { return info_.fps > 0.0 ? static_cast<double>(playhead_) / info_.fps : 0.0; }
    [[nodiscard]] bool playing() const { return playing_; }
    // The picture is the playhead's frame.
    [[nodiscard]] bool settled() const { return hasPicture_ && shown_ == playhead_; }
    // Plays from the playhead (from the start when it is on the last frame).
    void play();
    void pause();
    void toggle() { playing_ ? pause() : play(); }
    // Moves the playhead (clamped to the clip); playing continues from there.
    void seek(std::uint64_t frame);
    // Pauses and moves the playhead by `delta` frames (clamped).
    void step(int delta);

private:
    struct Queued {
        std::uint64_t generation = 0;
        assets::VideoFrame frame;
    };
    void work();
    void jump(std::uint64_t frame);

    std::filesystem::path file_;
    SinkFactory makeSink_;

    // UI thread only.
    assets::VideoStreamInfo info_;
    bool opened_ = false;
    std::unique_ptr<TextureSink> sink_;
    std::uint64_t texture_ = 0;
    bool hasPicture_ = false;
    std::uint64_t shown_ = 0;
    std::uint64_t playhead_ = 0;
    bool playing_ = false;
    double clock_ = 0.0;         // the last `pump` time
    double playClock_ = 0.0;     // the clock when the playhead was last (re)based while playing
    std::uint64_t playFrom_ = 0; // the playhead then

    // Shared with the worker.
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::string error_;
    bool openDone_ = false;
    assets::VideoStreamInfo workerInfo_;
    std::uint64_t want_ = 0;
    std::uint64_t generation_ = 0;
    bool wantPlaying_ = false;
    std::deque<Queued> queue_;
    bool stopping_ = false;
    std::thread thread_;
};

} // namespace avgen::ui::kit
