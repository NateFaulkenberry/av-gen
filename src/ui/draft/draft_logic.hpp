#pragma once

// The Draft view's UI half, ImGui-free (114 Phase D2; A3 section 4.4). It renders no decisions of its own: what the
// switch, the badge and the popover show is what `view.get_state` reports, word for word.
//
//   - `Report`: `view.get_state` parsed. `badgeSegments` is the chip's text, one segment per engine row.
//   - `switchGate`: the Full | Draft switch's state (a viewport host, the show, the engine's own gate).
//   - `ForcedChip`: `FULL · output open`, the reason the person's Draft was set aside.
//   - `StillKey` and `stillStale`: the staleness rule of a "Render this view" still.
//   - `ViewCapture`: the Render-this-view controller (submit, progress, cancel, the still, its drop).
//   - `ParticleSettle`: the pre-roll badge after a scrub on a scene with particles (ADR-2235).

#include "ui/session/gates.hpp"
#include "ui/session/job_feed.hpp"
#include "ui/session/session_client.hpp"
#include "ui/session/views.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::studio {
struct StudioStore;
}

namespace avgen::ui::draft {

using Clock = std::chrono::steady_clock;

// ---- the state report ---------------------------------------------------------------------------------------------

// One `features[]` row: a heavy feature whose treatment in force is not Full.
struct Row {
    std::string feature;
    std::string label;
    std::string treatment; // "reduced", "standin", "hidden"
    std::string standIn;
    std::string detail;
    // The badge's words for the row (115's per-row string, U-6, is not in the engine yet): `label: stand-in text` for a
    // stand-in that names itself, else `label: treatment`. Nothing is added to what the engine said.
    [[nodiscard]] std::string segment() const;
    friend bool operator==(const Row&, const Row&) = default;
};

// One `declared[]` entry: what the override popover offers.
struct Declared {
    std::string feature;
    std::string label;
    std::string defaultTreatment;
    std::vector<std::string> supported; // in the engine's order
    friend bool operator==(const Declared&, const Declared&) = default;
};

struct Report {
    bool known = false; // a view.get_state has been read
    bool draft = false;
    std::optional<std::string> reason; // "output open", "share open", "performance mode", "requested"; null: none
    std::vector<Row> rows;
    std::vector<Declared> declared;
    std::string clock = "ambient"; // "frozen", "ambient", "running"
    std::vector<std::string> present; // the declared features the open scene has
    std::vector<std::string> hidden;  // the layers turned off for looking
    friend bool operator==(const Report&, const Report&) = default;

    [[nodiscard]] const Row* row(const std::string& feature) const;
    // The treatment in force for a declared feature (a feature with no row is at full).
    [[nodiscard]] std::string treatmentOf(const std::string& feature) const;
};

// Tolerant: a missing key leaves the default, a wrong type is skipped.
[[nodiscard]] Report parseReport(const nlohmann::json& j);

// ---- the Layers panel (Inspect): what the open scene has that can be turned off to see the rest -----------------------

struct Layer {
    std::string feature; // the engine's id: "volume", "clouds"...
    std::string label;   // the panel's word: "Fog", "Clouds"
    bool on = true;      // drawn
    friend bool operator==(const Layer&, const Layer&) = default;
};

// The layers to list: the declared features the scene has whose declaration implements `hidden`, in the engine's order,
// each on unless it is in `hidden`. A feature the scene does not have is not listed, and neither is one that cannot be
// turned off.
[[nodiscard]] std::vector<Layer> layerList(const Report& report);
// "Layers" or "Layers (2 off)": the panel's tab.
[[nodiscard]] std::string layersTitle(const Report& report);

// `DRAFT`, one segment per row in engine order, then `Clock: <clock>`. Empty when the report is not Draft.
[[nodiscard]] std::vector<std::string> badgeSegments(const Report& report);
[[nodiscard]] std::string badgeText(const Report& report); // the segments joined with " · "
// The row's tooltip: its detail, or "" when the engine gave none.
[[nodiscard]] std::string rowTooltip(const Row& row);
// "Cloud layer" (treatment word) for the popover's radios.
[[nodiscard]] std::string treatmentWord(const std::string& treatment);

// ---- the switch ---------------------------------------------------------------------------------------------------

enum class SwitchState : std::uint8_t {
    Absent,   // no viewport on this host, or the Live workspace: the switch is not drawn
    Enabled,
    Disabled, // drawn disabled, with `reason`
};

struct SwitchFacts {
    bool workspaceHasSwitch = true; // Live (Perform) never shows it
    bool projectOpen = false;
    session::Gate setModeGate;      // `store.availability.gate(view.set_mode)`
    bool showActive = false;        // an output, a share or performance mode is open (store.show)
    std::vector<std::string> showReasons; // verbatim from session.info
    bool draft = false;             // the engine's mode now
};

struct SwitchView {
    SwitchState state = SwitchState::Absent;
    std::string reason; // why not (Disabled)
    // Full is always accepted, so a disabled switch can still go back to Full when it is in Draft.
    bool canLeaveDraft = false;
};
[[nodiscard]] SwitchView switchView(const SwitchFacts& facts);

// `FULL · output open`: the person asked for Draft, and an audience (an output, a share, performance mode) set it
// aside. Shown while the reason holds, and for `kFor` after the engine's reason stops being reported.
class ForcedChip {
public:
    static constexpr std::chrono::seconds kFor{5};
    // Every frame, with the engine's report and the time.
    void update(const Report& report, bool showActive, Clock::time_point now);
    [[nodiscard]] std::optional<std::string> text() const;
    void clear() { reason_.clear(); }

private:
    std::string reason_;
    std::optional<Clock::time_point> goneAt_;
    bool expired_ = false;
};

// ---- the still's key and its staleness rule -----------------------------------------------------------------------

struct StillKey {
    std::array<float, 3> eye{};
    std::array<float, 3> aim{};
    float fovDegrees = 0.0f;
    std::uint64_t projectRevision = 0;
    std::uint64_t sceneRevision = 0;
    double time = 0.0;
    int canvasWidth = 0;
    int canvasHeight = 0;
    bool draft = false; // the view mode
};

// What differs between the key a still was made for and the key now; "" when nothing does. The pose epsilon is 1e-4 m
// on the eye and aim and 0.01 degrees on the view direction and the field of view.
[[nodiscard]] std::string keyDifference(const StillKey& made, const StillKey& now);
[[nodiscard]] inline bool stillStale(const StillKey& made, const StillKey& now) { return !keyDifference(made, now).empty(); }

// ---- Render this view ---------------------------------------------------------------------------------------------

struct CaptureFacts {
    bool projectOpen = false;
    bool folderKnown = false;   // the still is written beside the project: an unsaved project has no folder
    session::Gate captureGate;  // `store.availability.gate(render.capture)`
    bool showActive = false;
    bool running = false;       // a Render-this-view job is in flight
};
// The button's state: Enabled, or Disabled/Busy/Locked with the reason. Hidden when render.capture is not in this build.
[[nodiscard]] session::Gate captureGate(const CaptureFacts& facts);

// The size of the still: the canvas's aspect, at most `maxLong` px on the long edge, never larger than the canvas.
[[nodiscard]] std::pair<int, int> stillSize(int canvasWidth, int canvasHeight, int maxLong = 1920);

// `render.capture`'s arguments: the viewport camera, Full, `history: seek` at the transport time.
[[nodiscard]] nlohmann::json captureArgs(const StillKey& key, const std::string& relativePath, int width, int height);
// `renders/view/view-<n>.png`, relative to the project folder.
[[nodiscard]] std::string capturePath(std::uint64_t serial);

// "rendered 14 s ago".
[[nodiscard]] std::string agoText(std::chrono::seconds age);

// The still's chip: `FULL · offline path · 14 s ago`.
[[nodiscard]] std::string stillChipText(std::chrono::seconds age);

class ViewCapture {
public:
    enum class Phase : std::uint8_t {
        Idle,
        Submitting, // render.capture called, the job id not back yet
        Running,    // the job is queued, loading or rendering
        Ready,      // the still is on disk and matches the view: drawn over the viewport
        Late,       // finished, but the view moved while it ran: nothing is overlaid
        Failed,
    };

    struct Still {
        std::filesystem::path file;
        StillKey key;
        Clock::time_point finished{};
    };

    [[nodiscard]] Phase phase() const { return phase_; }
    [[nodiscard]] bool busy() const { return phase_ == Phase::Submitting || phase_ == Phase::Running; }
    [[nodiscard]] const std::string& jobId() const { return job_; }
    // The still to draw now; null unless Ready.
    [[nodiscard]] const Still* still() const { return phase_ == Phase::Ready ? &still_ : nullptr; }
    // The last finished still, even if dropped (it stays in Results): its file.
    [[nodiscard]] const std::optional<std::filesystem::path>& lastFile() const { return last_; }
    // A line for the toast when the view changed under the job, or the job failed; "" otherwise. Taken once.
    [[nodiscard]] std::string takeNote();
    [[nodiscard]] const std::string& error() const { return error_; }
    // True once after a still was dropped for the view having changed.
    [[nodiscard]] bool takeDropped() {
        const bool d = dropped_;
        dropped_ = false;
        return d;
    }
    // The progress words: "Rendering full frame · loading project 41%" (the job's own phase), or the held/wait state.
    [[nodiscard]] std::string progressText() const;
    [[nodiscard]] double progress() const { return progress_; }

    // Submits the capture. `projectFolder` is where the file goes (renders/view/). False when refused here (a job is
    // already in flight); the Session's refusals arrive through the call's completion and set Failed.
    bool request(session::SessionClient& client, const StillKey& key, const std::filesystem::path& projectFolder,
                 std::uint64_t generation);
    // `request`'s two halves, for a caller that makes the call itself (and for the tests): `begin` starts the request
    // and returns render.capture's arguments (nothing when a job is already in flight); `submitted` takes its result.
    [[nodiscard]] std::optional<nlohmann::json> begin(const StillKey& key, const std::filesystem::path& projectFolder,
                                                      std::uint64_t generation);
    void submitted(const api::CallResult& result);
    // Asks the engine to cancel the running job.
    void cancel(session::SessionClient& client);
    // Every frame: follows the job in `jobs`, and drops a still whose key no longer matches `now`.
    void update(const std::vector<session::JobEntry>& jobs, const StillKey& now, std::uint64_t generation,
                Clock::time_point at);
    // A project switch: forgets everything.
    void reset();
    // Dismiss: the still goes; the file stays in Results.
    void dismiss();

private:
    Phase phase_ = Phase::Idle;
    std::string job_;
    StillKey asked_;
    std::filesystem::path file_;
    Still still_;
    std::optional<std::filesystem::path> last_;
    std::string note_;
    std::string error_;
    std::string phaseText_;
    session::JobView view_;
    double progress_ = 0.0;
    bool dropped_ = false;
    std::uint64_t serial_ = 0;
    std::uint64_t generation_ = 0;
    bool changedWhileRunning_ = false;
    bool cancelAsked_ = false;
};

// ---- the particle pre-roll badge ----------------------------------------------------------------------------------

// ADR-2235: after a scrub, the editor viewport has not played the particles in, so standing emitters can differ from
// the film. The badge reads "Particles settling" until playback since the scrub has covered `seconds` (the longest
// particle lifetime alive at the new time); "Render this view" is the exact path.
class ParticleSettle {
public:
    // The time the person moved to (a seek) and the pre-roll seconds the scene's particles need there (0: no particles).
    void scrubbed(double time, double prerollSeconds);
    // Every frame: whether the transport plays, and the frame's dt.
    void update(bool playing, double dt);
    [[nodiscard]] bool showing() const { return needed_ > 0.0 && played_ < needed_; }
    [[nodiscard]] double needed() const { return needed_; }
    [[nodiscard]] double played() const { return played_; }
    // "Particles settling" while playback is filling the pools; "Particles may differ from the render" parked.
    [[nodiscard]] std::string text(bool playing) const;
    [[nodiscard]] static std::string tooltip();
    void clear() { needed_ = played_ = 0.0; }

private:
    double needed_ = 0.0;
    double played_ = 0.0;
};

// ---- the held frame -----------------------------------------------------------------------------------------------

// U-11 (A3 section 4.4; plan section D): while the Draft view is parked on a frozen clock and nothing about the picture
// has changed, the editor re-presents the last scene image and redraws only the interface, so Neon Dreams' roughly 70 ms
// scene frame is not paid 60 times a second for the same picture. It is Draft's alone: Full keeps converging (the clouds'
// and the ambient occlusion's temporal history), and a render job, a show, live input, a playing transport or an
// ambient clock always draw.
//
// Everything that can change the picture is in the facts: the camera, the revisions the engine counts itself (the
// Session's are polled), the selection, the time, the canvas, and the pointer (a hover highlight follows it). A frame
// is held only after `kSettle` identical frames in a row, so the temporal history has settled into the picture that is
// held. The first frame that differs draws.
struct HeldFrameFacts {
    bool draft = false;
    bool parked = false;      // the transport is not playing
    bool frozen = false;      // the parked clock is frozen
    bool jobInLoop = false;   // a render job is stepping in this loop
    bool liveInput = false;   // live audio or MIDI drives the scene
    bool pointerBusy = false; // the pointer moved, a button or a key is down, or a control is being dragged
    std::array<float, 3> eye{};
    std::array<float, 3> aim{};
    float fovDegrees = 0.0f;
    std::uint64_t projectRevision = 0;
    std::uint64_t sceneRevision = 0;
    std::uint64_t selectionVersion = 0;
    double time = 0.0;
    int canvasWidth = 0;
    int canvasHeight = 0;
    std::uint64_t debugVersion = 0; // the inspection overlays queued this frame
    std::uint64_t viewVersion = 0; // changes when the view mode, an override or the quality rung does
    friend bool operator==(const HeldFrameFacts&, const HeldFrameFacts&) = default;
    [[nodiscard]] bool eligible() const {
        return draft && parked && frozen && !jobInLoop && !liveInput && !pointerBusy;
    }
};

class HeldFrame {
public:
    static constexpr int kSettle = 30;
    // Once a frame: true when the scene should not be drawn this frame (the last image stays).
    [[nodiscard]] bool hold(const HeldFrameFacts& facts);
    [[nodiscard]] std::uint64_t held() const { return held_; }  // frames held since the start
    [[nodiscard]] std::uint64_t drawn() const { return drawn_; } // frames drawn since the start
    [[nodiscard]] bool holding() const { return holding_; }
    // Forget the last picture (a project switch, a device loss): the next frames draw.
    void reset() {
        last_.reset();
        same_ = 0;
        holding_ = false;
    }

private:
    std::optional<HeldFrameFacts> last_;
    int same_ = 0;
    bool holding_ = false;
    std::uint64_t held_ = 0;
    std::uint64_t drawn_ = 0;
};

} // namespace avgen::ui::draft
