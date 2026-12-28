#pragma once

// MIDI clock as a tempo source (ADR-021 follow-up): consumes system real-time messages (Clock =
// 24 pulses per quarter note, Start, Continue, Stop, and the song position pointer) and produces a tempo, a beat phase 0..1, a
// beat count and a running flag. The tempo is a median-filtered estimate over the last 24..48
// tick intervals: the median of the window gates each new interval (a dropped or doubled tick
// is far from it and is discarded; a run of gated intervals is a real tempo change and flushes
// the window), and the tempo is the mean of the accepted intervals, which telescopes to the span
// of the window so per-tick jitter cancels instead of accumulating. Two time bases are kept
// apart: message timestamps measure tick intervals (a message without one uses the frame time
// passed to feed()), and the frame time extrapolates the phase between ticks.

#include "control/midi.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace avgen::control {

class MidiClockTracker {
public:
    static constexpr int kTicksPerBeat = 24;
    static constexpr std::size_t kMaxIntervals = 48;
    static constexpr std::size_t kMinIntervals = 24; // until then the tempo is a plain mean
    // Without a tick for this long the clock is considered stopped (device gone).
    static constexpr std::uint64_t kTimeoutNs = 2'000'000'000ull;
    static constexpr std::size_t kGateMinIntervals = 8; // the median gate needs some history
    static constexpr int kTempoJumpRun = 4;             // gated intervals in a row = tempo change
    static constexpr double kPresenceSeconds = 0.5;     // without a tick for this long the live tempo lets go of it

    // Feeds one message; anything but Clock/Start/Continue/Stop/SongPosition is ignored. `frameNs` is the
    // engine's frame time (used as the timestamp when the message carries none, and as the base
    // for phase extrapolation). Returns true when the message was a clock message.
    bool feed(const MidiMessage& message, std::uint64_t frameNs);
    // Per frame: extrapolates the phase to `frameNs`, applies the timeout, latches the beat event.
    void advance(std::uint64_t frameNs);
    void reset();

    [[nodiscard]] bool running() const { return running_; }
    [[nodiscard]] double bpm() const { return bpm_; }          // 0 until two ticks were seen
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
    void onTick(std::uint64_t stampNs, std::uint64_t frameNs);
    void acceptInterval(std::uint64_t intervalNs);
    void recomputeTempo();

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
    std::vector<std::uint64_t> intervals_; // ring of recent tick intervals (ns)
    std::size_t intervalCursor_ = 0;
    int rejectedRun_ = 0;
    double medianIntervalNs_ = 0.0;
    double meanIntervalNs_ = 0.0;
    double bpm_ = 0.0;
    double phase_ = 0.0;
};

} // namespace avgen::control
