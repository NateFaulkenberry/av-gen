#pragma once

// MIDI clock as a tempo source (ADR-021 follow-up): consumes system real-time messages (Clock =
// 24 pulses per quarter note, Start, Continue, Stop, and the song position pointer) and produces a tempo, a beat phase 0..1, a
// beat count and a running flag. The tempo (ADR-3359) is the slope of a straight line fitted to the times of the
// last 192 ticks (eight beats), tick number against time, so one tick's jitter counts for little and the estimate has
// no bias. Ticks far from the line (a late burst) are left out of the fit. When the newest ticks leave the line that
// the older ones give, either the tempo has changed, and the older ticks are forgotten, or a tick was lost on the way
// and the later ones are one number further on. Two time bases are kept apart: message timestamps time the ticks (a
// message without one uses the frame time passed to feed()), and the frame time extrapolates the phase between ticks.

#include "control/midi.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace avgen::control {

class MidiClockTracker {
public:
    static constexpr int kTicksPerBeat = 24;
    static constexpr std::size_t kWindowTicks = 192; // eight beats: the longest stretch the tempo is fitted over
    // Without a tick for this long the clock is considered stopped (device gone).
    static constexpr std::uint64_t kTimeoutNs = 2'000'000'000ull;
    static constexpr double kPresenceSeconds = 0.5;     // without a tick for this long the live tempo lets go of it

    // Feeds one message; anything but Clock/Start/Continue/Stop/SongPosition is ignored. `frameNs` is the
    // engine's frame time (used as the timestamp when the message carries none, and as the base
    // for phase extrapolation). Returns true when the message was a clock message.
    bool feed(const MidiMessage& message, std::uint64_t frameNs);
    // Per frame: extrapolates the phase to `frameNs`, applies the timeout, latches the beat event.
    void advance(std::uint64_t frameNs);
    void reset();
    // Where the sender's count stands, for a recording to carry: a replay that starts there places the beat as it was.
    struct Place {
        bool running = false;
        bool haveTick = false;
        std::uint64_t ticks = 0;
    };
    [[nodiscard]] Place place() const { return {running_, haveTick_, ticks_}; }
    // Forgets everything, the tempo too, and counts on from `place`.
    void resumeAt(const Place& place) {
        reset();
        running_ = place.running;
        started_ = place.running;
        haveTick_ = place.haveTick;
        ticks_ = place.ticks;
    }

    [[nodiscard]] bool running() const { return running_; }
    [[nodiscard]] double bpm() const { return bpm_; }          // 0 until two ticks were seen
    // The number to put on a screen: `bpm()` to a tenth, held until the estimate moves by more than its own doubt.
    [[nodiscard]] double shownBpm() const { return shownBpm_; }
    [[nodiscard]] double beatPhase() const { return phase_; }  // 0..1, extrapolated per frame
    [[nodiscard]] std::uint32_t beatCount() const { return static_cast<std::uint32_t>(ticks_ / kTicksPerBeat); }
    [[nodiscard]] bool beatEvent() const { return beatEvent_; } // a beat boundary passed since the last advance()
    // Clocks received since Start (the first one is tick 0, the downbeat).
    [[nodiscard]] std::uint64_t tickCount() const { return ticks_ + (haveTick_ ? 1 : 0); }
    [[nodiscard]] bool hasTempo() const { return bpm_ > 0.0; }

    // ---- the live beat clock's reading (ADR-3359) ----
    // Clocks are arriving (a Stop does not end this: many senders keep their clock running) and give a tempo.
    [[nodiscard]] bool present() const { return bpm_ > 0.0 && tickSeen_ && sinceTickSeconds() <= kPresenceSeconds; }
    [[nodiscard]] double sinceTickSeconds() const {
        return nowNs_ > anyTickFrameNs_ ? static_cast<double>(nowNs_ - anyTickFrameNs_) * 1e-9 : 0.0;
    }
    // Running with a tick received, so `position` means something.
    [[nodiscard]] bool placed() const { return running_ && haveTick_; }
    [[nodiscard]] double position() const { return static_cast<double>(ticks_ / kTicksPerBeat) + phase_; }
    // Grows at the first tick after a Start or Continue: the sender has said where the song is.
    [[nodiscard]] std::uint64_t relocations() const { return relocations_; }

private:
    struct Tick {
        std::int64_t number = 0; // the sender's count, as far as it can be told
        double at = 0.0;         // ns
    };
    void onTick(std::uint64_t stampNs, std::uint64_t frameNs);
    void addToWindow(double atNs);
    void forgetWindow(); // a hole in the stream: the tempo is held until the new ticks say otherwise
    void estimate();
    [[nodiscard]] std::size_t changedAt(std::size_t split, double at, double mean, double period, double sigma) const;

    bool running_ = false;
    bool started_ = false;      // a Start/Continue was seen (clocks before it free-run the clock)
    bool pendingBeat_ = false;
    bool beatEvent_ = false;
    std::uint64_t ticks_ = 0;       // index of the last received clock since Start (0 = downbeat)
    bool haveTick_ = false;         // a clock was received since Start
    std::uint64_t lastStampNs_ = 0;   // message time base
    std::uint64_t lastTickFrameNs_ = 0; // frame time base
    bool haveLastTick_ = false;
    bool tickSeen_ = false;
    bool relocatePending_ = false;
    std::uint64_t anyTickFrameNs_ = 0;
    std::uint64_t nowNs_ = 0;
    std::uint64_t relocations_ = 0;
    std::vector<Tick> window_;
    int sinceLostTick_ = 0;        // ticks since one was last found missing or doubled
    bool transportSinceTick_ = false;
    double periodNs_ = 0.0;        // the fitted time from one tick to the next
    double heldBpm_ = 0.0;         // the tempo before the last hole
    double shownBpm_ = 0.0;
    double bpm_ = 0.0;
    double phase_ = 0.0;
};

} // namespace avgen::control
