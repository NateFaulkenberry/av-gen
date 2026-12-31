#pragma once

// The ends of a show, as logic (ADR-2416; Studio UI overhaul plan Phase F, piece F-3). ImGui-free, engine-free.
//
//   ShowRides   Rides during a show do not mark the project unsaved (owner, 2026-12-07): the performer's writes are
//               quiet (`EnginePerformerPort::quiet`). So that nothing is lost or kept by accident, the values the five
//               controls held when the show began are remembered, and when the show stops the ones that moved are
//               listed once: "Keep the values the show ended on" (the project becomes unsaved, as a deliberate edit
//               would make it) or "Put them back" (the remembered values are written again, quietly). Smoothing is
//               the machine's, not the project's, so it is neither remembered nor asked about.
//   HeldChord   Leaving Perform is deliberate: a button, or a chord held for a moment. A tap does nothing, and Esc
//               does nothing at all, so a stray key mid-show cannot drop the performer out of the show.

#include "ui/studio/performer_controls.hpp"

#include <string>
#include <utility>
#include <vector>

namespace avgen::ui::studio {

// Whether the control's value lives in the project (smoothing lives in the machine's settings).
[[nodiscard]] bool performerControlInProject(PerformerControl id);

struct RideChange {
    PerformerControl id = PerformerControl::Gain; // of the seven; one of the project's own is named by its label
    double before = 0.0; // when the show began
    double after = 0.0;  // now
    std::string label;   // "Gain"
    std::string text;    // "Gain +0.0 dB -> +2.0 dB"
};

class ShowRides {
public:
    // The show begins: remember what the project's controls hold. A control the project does not have is skipped.
    void begin(const PerformerPort& port);
    [[nodiscard]] bool active() const { return active_; }
    // The controls that hold another value than at the start (project controls only), in control order.
    [[nodiscard]] std::vector<RideChange> changes(const PerformerPort& port) const;
    // Writes the remembered values back (through the port, which is quiet in a show).
    void putBack(PerformerPort& port) const;
    // The show is over and the question answered (or there was none).
    void end();

private:
    struct Remembered {
        PerformerControl id;
        double value;
    };
    std::vector<Remembered> start_;
    std::vector<std::pair<params::PerformControl, double>> project_; // ADR-3421: the project's own controls
    bool active_ = false;
};

// How different two values must be to count as a ride (a control at rest reads back within this).
inline constexpr double kRideEpsilon = 1e-3;

// "Keep the values the show ended on?" and the line per change; empty when nothing moved.
struct RideQuestion {
    std::string title;
    std::vector<std::string> lines;
    [[nodiscard]] bool asked() const { return !lines.empty(); }
};
[[nodiscard]] RideQuestion rideQuestion(const std::vector<RideChange>& changes);

class HeldChord {
public:
    explicit HeldChord(double holdSeconds = 1.2) : hold_(holdSeconds) {}
    // Once per frame with whether the chord is down and the frame's seconds. True on the frame the hold completes, once
    // per press: it has to be released before it can fire again.
    bool update(bool down, double dtSeconds);
    [[nodiscard]] double progress() const; // 0..1, for the ring the view draws
    [[nodiscard]] bool holding() const { return held_ > 0.0; }

private:
    double hold_;
    double held_ = 0.0;
    bool fired_ = false;
};

} // namespace avgen::ui::studio

namespace avgen::ui::studio {

struct AgentsSlice;

// F-10 (ADR-2417): Perform's one line about the assistant. Empty unless a task is held because the show runs. There is
// no button: the task resumes only after the person has left Perform, through Create's own controls.
[[nodiscard]] std::string performAgentLine(const AgentsSlice& agents);
inline constexpr const char* kAgentResumeHint = "It resumes from Create after you leave Perform.";

} // namespace avgen::ui::studio
