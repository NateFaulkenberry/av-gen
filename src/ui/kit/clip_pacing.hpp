#pragma once

// The clip player's timing and buffering decisions (ADR-2730), GPU-free and thread-free so the CPU suite
// checks them: which frame the clock names, when the decoder reads on and when it repositions, and the ring of decoded
// frames between the decode thread and the UI thread.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace avgen::ui::kit::clip {

// The pump's own period (the display's frame interval while the UI keeps up), smoothed: the playhead is read half a
// period late so that, when the display's rate is a multiple of the clip's, frame changes fall between pumps instead of
// on them, where a pump's jitter would show a frame twice and skip the next.
class PumpPeriod {
public:
    // One pump `dt` seconds after the last. Gaps outside 1/480 s .. 1/15 s (a stall, a hidden window) are not a period.
    void add(double dt);
    // The median of the last few periods (1/60 s before any): one long or short frame does not move it.
    [[nodiscard]] double seconds() const;

private:
    static constexpr std::size_t kKeep = 15;
    double recent_[kKeep] = {};
    std::size_t count_ = 0;
    std::size_t next_ = 0;
};

// The frame a playing clip shows `elapsed` seconds after it started on frame `from`: the clip's own clock, never the
// count of pumps, so a slow pump drops frames and never slows the clip. `pumpPeriod` is PumpPeriod::seconds(). Clamped
// to the last frame.
[[nodiscard]] std::uint64_t frameAt(std::uint64_t from, double elapsed, double fps, double pumpPeriod,
                                    std::uint64_t frames);

// How many frames the decoder keeps ready beyond the playhead while playing, and the ring that holds them.
inline constexpr std::size_t kAhead = 4;
inline constexpr std::size_t kRingSlots = 8;

// What the decode thread does next while playing, with the reader about to return `next` and the clock at `want`.
struct DecodeStep {
    bool seek = false;           // reposition the reader on `seekTo` first
    std::uint64_t seekTo = 0;
    bool dropDisposable = false; // pass over the frames nothing refers to without decoding them (catching up)
};
// What the decode thread has measured, in seconds per clip frame the reader moved on, and the clip's keyframes
// (assets::VideoStreamInfo::keyframes).
struct DecoderCosts {
    double frameSeconds = 0.0; // reading every frame
    double dropSeconds = 0.0;  // reading on while dropping disposable frames
    double seekSeconds = 0.0;  // the last reposition, up to its first frame
};
// Up to `kLate` frames behind the clock the decoder reads every frame, and a frame shown a moment late is still shown.
// Further behind it reads on dropping the frames nothing refers to (most B-frames: a quarter of the work), so it catches
// up while the frames it does decode keep the picture moving. If even that leaves the picture more than `kMaxLag` behind
// and it cannot catch up soon, it repositions on the first keyframe the clock will not have passed when the reposition is
// done (a reposition decodes from the keyframe at or before its frame, so a keyframe is the cheapest place to land), or
// on the clock's frame ahead when no keyframe is left. Past the clock (a jump back) it repositions on the clock's frame.
// Frames are dropped on the clock; the clip never plays slower than its rate for longer than `kMaxLag`.
inline constexpr std::uint64_t kLate = 6;
inline constexpr double kMaxLag = 0.5;
[[nodiscard]] DecodeStep planPlaying(std::uint64_t next, std::uint64_t want, double fps, const DecoderCosts& costs,
                                     const std::vector<std::uint64_t>& keyframes, std::uint64_t frames);

// Keeping the picture with the sound (ADR-3379). The sound is never touched: the picture's clock moves to it, and only by
// whole pump periods, so the pumps keep their place between the clip's frame changes (the pacing above) and a correction
// is one frame held a refresh longer or shorter. `error` is the sound's time minus the picture's, sampled once a pump; it
// is smoothed, since a device takes its samples a buffer at a time and its position moves in steps.
class SoundFollow {
public:
    // Seconds to add to the picture's clock now (0, or a whole number of `pumpPeriod`s, either sign).
    [[nodiscard]] double update(double error, double dt, double pumpPeriod);
    void reset() { error_ = 0.0; }
    [[nodiscard]] double error() const { return error_; } // the smoothed error that is left

private:
    double error_ = 0.0;
};
inline constexpr double kSoundSmoothing = 0.5; // the time constant the error is smoothed over, seconds
inline constexpr double kSoundSlack = 0.015;   // no correction while the smoothed error is within this (or a pump)

// The decoded frames between the decode thread and the UI thread: a fixed set of slots whose buffers are reused, so a
// 1080p frame is never a fresh 8 MB allocation. Not locked: the player holds its mutex around every call, and fills or
// uploads a slot's pixels outside it (a slot being written or shown belongs to one thread).
class FrameRing {
public:
    explicit FrameRing(std::size_t slots = kRingSlots);

    struct Slot {
        std::uint64_t index = 0;      // the clip frame it holds
        std::uint64_t generation = 0; // the player's jump count when it was decoded
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::vector<std::uint8_t> pixels;
    };

    // A free slot for the decoder to fill (-1: none free).
    [[nodiscard]] int acquire();
    // The decoder filled `slot` with `index` of `generation`.
    void publish(int slot, std::uint64_t index, std::uint64_t generation);
    // The decoder gives `slot` back unfilled.
    void abandon(int slot);
    // The newest ready frame of `generation` at or before `playhead`, now held for upload (-1: none). Ready frames
    // older than it, and frames of any other generation, are freed; `dropped` counts the frames of this generation
    // freed without being shown.
    [[nodiscard]] int take(std::uint64_t playhead, std::uint64_t generation, std::size_t* dropped = nullptr);
    // The UI thread is done with a slot `take` gave it.
    void release(int slot);
    // Frees every ready frame (a jump); slots being written or shown are left to their thread.
    void clear();

    [[nodiscard]] Slot& slot(int i) { return slots_[static_cast<std::size_t>(i)]; }
    [[nodiscard]] std::size_t ready() const;
    [[nodiscard]] std::size_t ready(std::uint64_t generation) const;
    [[nodiscard]] bool hasFree() const;
    [[nodiscard]] std::size_t size() const { return slots_.size(); }

private:
    enum class State { Free, Writing, Ready, Held };
    std::vector<Slot> slots_;
    std::vector<State> state_;
};

} // namespace avgen::ui::kit::clip
