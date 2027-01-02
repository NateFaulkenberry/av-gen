#pragma once

// Perform's monitor, as logic (ADR-2407; Studio UI overhaul plan Phase F, piece F-5). ImGui-free, engine-free: the view
// (F-3) fills `MonitorInputs` from what the host already measures and draws `MonitorView`.
//
// It adds no measurement and no rule of its own where the legacy Live and Performance panels already have one:
//
//   frame graph        ui/frame_graph.hpp (`FrameRing`): the same ring, the same over-budget and spike rule
//   GPU against budget the live-quality view's `gpuMs` and `budgetMs` (ADR-1087); the legacy panel's "GPU x of y"
//   headroom           the frame budget minus the median frame of the last two seconds (the legacy panel's rule)
//   rung               the ladder's level, Auto or pinned, and the six-way choice the legacy Quality combo offers
//   dropped frames     paced: the controller's own deadline misses (ADR-1362), counted from the show's start; unpaced:
//                      frames over the frame budget since the start (the graph's "over budget")
//   even pictures      how many pictures were on the display for their turn, by the display's own times (ADR-3364)
//   MIDI, OSC, audio   the hub's and the live session's status; "last 0.2 s" from when a counter last moved
//   latency            the live session's measured MIDI-to-frame and snapshot-to-frame averages
//
// Nothing here may cost the show a frame: `update` is a few comparisons and one ring push.

#include "app/interactive_resolution.hpp"
#include "app/picture_evenness.hpp"
#include "ui/frame_graph.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::studio {

// ---- the rung's choice: Auto, then the five levels (the legacy Quality combo's order) -----------------------------

inline constexpr std::size_t kRungChoices = 1 + app::kLiveQualityLevels;
[[nodiscard]] const char* rungChoiceLabel(std::size_t index); // 0 "Auto", 1 "Ultra" .. 5 "Emergency"
[[nodiscard]] std::size_t rungChoiceIndex(const std::optional<app::LiveQualityLevel>& pinned);
// Index 0 is Auto (nullopt); an index out of range is also Auto.
[[nodiscard]] std::optional<app::LiveQualityLevel> rungFromChoice(std::size_t index);

// ---- inputs, one per frame ---------------------------------------------------------------------------------------

struct MonitorRung {
    bool available = false;      // the live editor has applied a rung (ControlPanel::LiveQualityView::available)
    bool automatic = true;
    std::string level;           // "High"
    double budgetMs = 0.0;       // the GPU budget the target implies
    double gpuMs = -1.0;         // smoothed; negative = no timing yet
    double cpuMs = -1.0;
    bool paced = false;
    int recentMisses = 0;
    bool atBottom = false;
    bool unsustainable = false;
    bool fromCommandLine = false; // --live-quality outranks the choice: the pin is read-only
    std::string lastDrop;
};

struct MonitorLive {
    // MIDI (the control hub's status and the live session's)
    bool midiOpen = false;
    std::string midiSource;       // the device, or "" for all
    std::size_t midiSources = 0;  // connected sources
    bool midiReceiving = false;   // a message in the last half second
    bool liveInputOff = false;    // ADR-3419: the MIDI is heard, the scene does not react to it
    std::uint64_t midiMessages = 0;
    // OSC
    bool oscOpen = false;
    std::uint16_t oscPort = 0;
    std::uint64_t oscMessages = 0;
    // Audio in
    bool audioOpen = false;
    std::string audioDevice;
    bool audioReceiving = false;
    std::string audioProblem; // ADR-3444: why the saved input is not heard; empty: nothing wrong
    float audioLevelDb = -120.0f;
    std::uint64_t audioDropped = 0;
    // Latency, averaged by the live session (ms); 0 = none measured
    double midiToFrameMs = 0.0;
    double snapshotToFrameMs = 0.0;
    // The analysis thread's cost: microseconds a frame for the timbre pass, and frames analysed (0 = not live)
    double timbreMicros = 0.0;
    std::uint64_t audioFrames = 0;
};

struct MonitorInputs {
    double frameIntervalMs = 0.0;
    double gpuFrameMs = -1.0;
    double cpuFrameMs = 0.0;
    double targetFps = 60.0;
    double frameBudgetMs = 1000.0 / 60.0;
    double medianFrameMs = -1.0; // the last ~2 s (PerformanceInsight), negative = unknown
    std::uint64_t controllerMissedDeadlines = 0; // InteractiveResolution::Stats::missedDeadlines, cumulative
    app::PictureReport pictures; // cumulative, like the misses
    MonitorRung rung;
    MonitorLive live;
};

// ---- the view ----------------------------------------------------------------------------------------------------

enum class Tone : std::uint8_t { Normal, Good, Warn, Off };

struct MonitorLine {
    Tone tone = Tone::Off;
    std::string text; // "MIDI nanoKONTROL2", "OSC :9000, last 0.2 s"
    friend bool operator==(const MonitorLine&, const MonitorLine&) = default;
};

// One of the numbers read from a distance: what it is now, and under it what it is of.
struct MonitorNumber {
    std::string value; // "60 fps", "--"
    Tone tone = Tone::Normal;
    std::string under; // "16.7 ms a frame"
    std::string more;  // after it, in `moreTone`: "2.3 ms spare", "over by 1.2 ms"
    Tone moreTone = Tone::Off;
    friend bool operator==(const MonitorNumber&, const MonitorNumber&) = default;
};

struct MonitorView {
    FrameGraph graph;
    FrameSeries series = FrameSeries::Frame;
    double graphSeconds = 10.0;
    double frameBudgetMs = 0.0;
    MonitorNumber frame;              // "60 fps", "16.7 ms a frame", "2.3 ms spare"
    MonitorNumber gpu;                // "11.2 ms", "GPU, of 14.7 ms"
    std::optional<double> headroomMs; // frame budget - median frame; nullopt when the median is unknown
    std::string rung;                 // "High, auto", "Medium, pinned", "No level yet"
    Tone rungTone = Tone::Normal;
    std::size_t rungChoice = 0;       // 0 Auto .. 5 Emergency, for the Auto|pin control
    bool rungReadOnly = false;        // the command line set it
    std::string rungNote;             // "At the lowest level, still over", "Last drop: ..." (may be empty)
    std::uint64_t dropped = 0;        // this show
    MonitorNumber drops;              // "0", "dropped this show"
    MonitorNumber even;               // "72%", "even, longest 83 ms": the last ten seconds
    std::string evenWhy;              // why `even` has no number, in full / ""
    std::string unevenText;           // "Held 312, short 298, missed 7": this show / ""
    MonitorLine midi, osc, audio;
    std::string analysis;             // "Analysis 120 us a frame, 5400 frames" / "" when audio is closed
    std::string latency;              // "Latency 23 ms" / "Latency --"
};

// How long a source counts as "active" for the line's tone (matches the live session's half second, widened to a
// second for OSC, which arrives in bursts).
inline constexpr double kActiveSeconds = 1.0;

// Headroom below this is "no margin", not good news: it is drawn in the normal colour, never green.
inline constexpr double kGoodHeadroomMs = 0.5;

// Fewer even pictures than this is visible judder: the line is drawn in the warning colour.
inline constexpr double kEvenPercent = 95.0;

class PerformMonitor {
public:
    // The show starts: counts restart, the history clears. `controllerMissedDeadlines` is its counter now.
    void beginShow(std::uint64_t controllerMissedDeadlines, double nowSeconds);
    // Once per presented frame. `nowSeconds` is any monotonic clock (the activity ages use it).
    void update(const MonitorInputs& in, double nowSeconds);

    [[nodiscard]] MonitorView view(FrameSeries series = FrameSeries::Frame, double graphSeconds = 10.0) const;

    [[nodiscard]] std::uint64_t dropped() const;

private:
    struct Activity {
        std::optional<std::uint64_t> last; // the counter at the last update
        double changedAt = -1.0;           // when it last moved; negative = never
        void observe(std::uint64_t count, double now);
        [[nodiscard]] std::optional<double> age(double now) const;
    };

    FrameRing ring_;
    MonitorInputs in_;
    double now_ = 0.0;
    bool seeded_ = false;
    std::uint64_t missBaseline_ = 0;
    std::optional<app::PictureCounts> pictureBaseline_; // the counts at the show's first frame
    std::uint64_t overBudget_ = 0; // unpaced: frames over the frame budget since the start
    Activity midi_, osc_;
};

} // namespace avgen::ui::studio
