#pragma once

// The Edit workspace's transport strip, the logic half, ImGui-free (ADR-2410; plan Phase E, E-2).
//
// The strip sits under the viewport: play, pause, stop, step back and forward, the time, a scrub bar, loop, rate and
// volume. Play, pause, stop, loop, rate and volume are Studio's own transport (safe in a show, as the live overlay
// says); a SEEK is a Session call. A drag on the scrub bar and a step both go through `sequencer.set_playhead`, so the
// one place that knows a seek moves a show's own clock (and refuses it) is the engine's. This file decides what the
// strip shows and sends; the drawing and the calls are edit_workspace.cpp's.

#include <array>
#include <optional>
#include <string>

namespace avgen::ui::edit {

// What the strip reads from the transport, once a frame.
struct TransportFacts {
    bool playing = false;
    double position = 0.0; // seconds
    double duration = 0.0; // seconds; 0 when the project states no length
    double rate = 1.0;
    double fps = 30.0;
    bool loop = false;
    float volume = 1.0f;
};

// "0:42.10", "3:51.00", "1:02:03.50"; never negative.
[[nodiscard]] std::string clockText(double seconds);
// "0:42.10 / 3:51.00", or "0:42.10" when the project has no stated length.
[[nodiscard]] std::string positionText(const TransportFacts& facts);

// Where a scrub bar position (0..1 across the bar) lands, clamped into the piece. Zero with no length.
[[nodiscard]] double scrubSeconds(double fraction, double duration);
// Where the playhead is across the bar (0..1); zero with no length.
[[nodiscard]] double scrubFraction(double position, double duration);

// One frame back or forward from `position`, clamped into the piece (`duration` 0: only below zero is clamped).
[[nodiscard]] double stepTarget(double position, int frames, double fps, double duration);

// The speeds the rate menu offers, and the label for one ("1x", "0.5x").
inline constexpr std::array<double, 5> kRates = {0.25, 0.5, 1.0, 2.0, 4.0};
[[nodiscard]] std::string rateLabel(double rate);

// A seek the scrub bar or a step wants sent. One is in flight at a time and the newest wins: dragging does not queue a
// call per frame behind a slow re-simulation, it sends the latest position when the last answer is in.
class SeekCoalescer {
public:
    // The position the person now wants. Replaces an unsent one.
    void want(double seconds) { wanted_ = seconds; }
    // The position to send now, if one is wanted and nothing is in flight.
    [[nodiscard]] std::optional<double> next(bool inFlight) {
        if (inFlight || !wanted_) {
            return std::nullopt;
        }
        const double out = *wanted_;
        wanted_.reset();
        return out;
    }
    [[nodiscard]] bool pending() const { return wanted_.has_value(); }
    void clear() { wanted_.reset(); }

private:
    std::optional<double> wanted_;
};

} // namespace avgen::ui::edit
