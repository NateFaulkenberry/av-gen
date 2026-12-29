#pragma once

// The review viewer's clip player (ADR-2730): one video file, decoded off the UI thread, shown through one texture.
//
// THE PLAYHEAD is a frame number. `seek`, `step` and `play` move it; while playing, `pump(now)` advances it with the
// clock at the clip's own frame rate (clip::frameAt: start frame + elapsed * fps, read half a pump late so a display
// whose rate is a multiple of the clip's never shows a frame twice and skips the next; a slow decode or a slow UI drops
// frames and never slows the clip), and stops it on the last frame. Everything the person sees is a frame the playhead
// names.
//
// THE WORKER owns the reader (assets::VideoReader) and runs at the user-interactive QoS, so builds loading every core
// do not starve it. Standing still (scrubbing, stepping, paused) it decodes exactly the playhead's frame; playing, it
// decodes ahead of the clock into a ring of reused frame buffers (clip::FrameRing), so the UI thread only uploads. Behind
// the clock it shows frames a moment late, reads on past later ones uncopied, or goes to a keyframe ahead of the clock,
// whichever brings a picture soonest (clip::planPlaying, with its measured costs). A jump bumps a generation: a frame
// decoded for an earlier one is dropped, never shown late; the reader stays where it is, so a step forward reads on.
//
// THE TEXTURE is one RGBA8 texture the size of the clip, made on the UI thread by `makeSink` once the file's size is
// known, and written in place by `pump` (one upload per new frame). The player is GPU-free: the sink is the seam.
// THE SOUND (ADR-3379) is kit::ClipSound's. The player only offers what it needs: the time its clock is at
// (`playSeconds`), how often the playhead jumped (`jumps`), and `followSound`, which moves the clock to the sound.
//
// UI thread: everything except the worker. `pump` once per frame.

#include "assets/video_reader.hpp"
#include "ui/kit/clip_pacing.hpp"
#include "ui/kit/image_cache.hpp"

#include <condition_variable>
#include <cstdint>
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

    // ---- the sound's view of the clock (ADR-3379) -------------------------------------------------------------------
    // Playing, and a pump has started the clock since the last jump.
    [[nodiscard]] bool clockRunning() const { return playing_ && !rebase_; }
    // The clip's time now by the playing clock (seconds from frame 0; not rounded to a frame).
    [[nodiscard]] double playSeconds() const;
    // Rises on every jump: a play, a pause, a seek, a step.
    [[nodiscard]] std::uint64_t jumps() const { return jumps_; }
    // The sound is at `seconds` of the clip now (after `pump`): the clock is moved toward it when they part
    // (clip::SoundFollow). The playhead never goes back while playing.
    void followSound(double seconds);

    // ---- counts since the player opened (measurement) -------------------------------------------------------------
    struct Stats {
        std::uint64_t shown = 0;   // frames uploaded to the texture
        std::uint64_t decoded = 0; // frames the reader returned
        std::uint64_t dropped = 0; // frames passed by the clock before they could be shown
    };
    [[nodiscard]] Stats stats() const;

private:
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
    clip::PumpPeriod period_;    // how often `pump` runs (the display's frame interval while the UI keeps up)
    double playClock_ = 0.0;     // the clock when the playhead was last (re)based while playing
    bool rebase_ = false;        // a jump since the last pump: the next pump is the play clock's zero
    std::uint64_t playFrom_ = 0; // the playhead then
    std::uint64_t jumps_ = 0;
    clip::SoundFollow follow_;
    double followAt_ = 0.0; // the clock at the last `followSound`

    // Shared with the worker.
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::string error_;
    bool openDone_ = false;
    assets::VideoStreamInfo workerInfo_;
    std::uint64_t want_ = 0;
    std::uint64_t generation_ = 0;
    bool wantPlaying_ = false;
    Stats stats_;
    clip::FrameRing ring_;      // decoded frames; a slot the UI thread holds is uploaded outside the lock
    bool stopping_ = false;
    std::thread thread_;
};

} // namespace avgen::ui::kit
