#pragma once

// The Go-live gate (ADR-2407; Studio UI overhaul plan Phase F, piece F-2). Pure: no ImGui, no engine, no Session calls,
// in the manner of `ui::UnsavedChangesGate` and the project flows.
//
// Stepping into Perform is a deliberate act, and nothing may be left behind that could stall or rewrite the show once
// it runs (RF4: Stop and undo during a go-live rewrites the world, so the gate settles it BEFORE performance mode turns
// on). The sheet lists what is true now and asks only about what needs a decision:
//
//   Saved     unsaved changes: Save and go live, or Go live unsaved        (a blocker until one is chosen)
//   Agent     a task holds the writer: Wait, Stop and keep, Stop and undo  (a blocker until it ends or is stopped)
//   Gesture   an open edit gesture (the operator session's transaction)    (a blocker; finish it)
//   Renders   running renders pause and resume after the show              (information only)
//   View      the view switches to Full                                    (information; `view.set_mode full` is always
//                                                                           accepted, and failing it refuses entry)
//   Show      a show is already active (an output, a share)                (a warning; Stop and undo may stall it)
//   React     the project has a song: The song, or My live input           (ADR-3444; one is chosen; never a blocker)
//
// The gate never calls anything. Each event returns the next `GoLiveStep` for the driver to perform (a Session call, an
// agent stop, performance mode on), and the driver reports the outcome back. Facts are re-read every frame through
// `update`, so a task that ends while the sheet is open, or an edit that begins during the view switch, is seen.

#include "ui/session/tool_id.hpp"
#include "ui/studio/store.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::studio {

// What the gate decides on, read from the store at one instant.
struct GoLiveFacts {
    std::string projectName;
    bool projectOpen = false;
    bool dirty = false;
    bool hasFile = false;  // the project is saved somewhere: Save needs no dialog
    bool writable = false; // the folder can be written
    bool agentHoldsWriter = false;
    std::string agentLabel; // the task's request, short
    std::string agentName = "Claude"; // ADR-3400: whose task it is
    bool agentDeciding = false; // a plan waits for the person: nothing has changed, nobody holds the writer
    bool gestureOpen = false;
    std::string gestureLabel;
    std::size_t rendersRunning = 0; // unfinished render jobs (held, paused or running)
    bool viewFull = true;
    bool showActive = false;       // any show reason, performance included
    bool performanceMode = false;  // already in Perform
    std::vector<std::string> showReasons; // verbatim: "output", "share", "performance"
    // ADR-3444: for a project with a song, the answer chosen beforehand (true: the live input). No value: no song.
    // Not in the store: the sheet's driver adds it.
    std::optional<bool> songAnswer;

    [[nodiscard]] static GoLiveFacts from(const StudioStore& store);
};

enum class GoLiveRowId : std::uint8_t { Saved, Agent, Gesture, Renders, View, Show, React };
enum class GoLiveRowState : std::uint8_t { Ok, Info, Warning, Blocker };

// What the person can press. Confirm and Cancel belong to the sheet; the rest to a row.
enum class GoLiveAction : std::uint8_t {
    SaveAndGoLive,
    GoLiveUnsaved,
    Wait,
    StopKeep,
    StopUndo,
    Confirm, // "Go live"
    Cancel,
    ReactSong,  // ADR-3444
    ReactInput, // ADR-3444
};
[[nodiscard]] const char* goLiveActionName(GoLiveAction action);

struct GoLiveRow {
    GoLiveRowId id = GoLiveRowId::Saved;
    GoLiveRowState state = GoLiveRowState::Ok;
    std::string text;
    std::vector<GoLiveAction> actions; // offered on this row (empty when none)
    std::string under;                 // a quieter line: what was asked, why it failed, what happens then
};

enum class GoLiveState : std::uint8_t {
    Idle,         // nothing asked
    Prompting,    // the sheet is up
    Saving,       // Save was chosen; waiting for the save
    StoppingTask, // Stop was chosen; waiting for the task to stop
    SwitchingView,// view.set_mode full is in flight
    Entering,     // the last step: performance mode on
    Done,         // in Perform
    Refused,      // the gate would not let it start; `refusal()` says why
    Cancelled,
};
[[nodiscard]] const char* goLiveStateName(GoLiveState state);

// What the driver is to do next.
struct GoLiveStep {
    enum class Kind : std::uint8_t {
        None,
        Save,             // project.save on the operator session; report `saveFinished`
        StopTask,         // ControlPlane::stopCurrentTask(keepChanges); report `taskStopped`
        SetViewFull,      // view.set_mode {mode: full}; report `viewSet`
        EnterPerformance, // PerformController::enter, then the shell moves to Perform; report `entered`
    };
    Kind kind = Kind::None;
    bool keepChanges = true;               // StopTask
    std::optional<session::ToolId> tool;   // Save, SetViewFull
    nlohmann::json arguments = nlohmann::json::object();
    [[nodiscard]] bool none() const { return kind == Kind::None; }
};

class GoLiveGate {
public:
    // Opens the sheet. A project is needed (Perform has nothing to show without one); when performance mode is already
    // on it ends at once as Done with `alreadyLive()` set (the shell just shows Perform).
    void begin(const GoLiveFacts& facts);

    // Every frame while the sheet is up. Returns a step when a Wait ended and nothing else stands in the way: the sheet
    // then goes on by itself.
    GoLiveStep update(const GoLiveFacts& facts);

    // A button. Returns the step it asks for (None for the choices that only change the sheet). Refused when the
    // sheet is not up, or the action is not offered (Confirm with a blocker standing stays on the sheet).
    GoLiveStep choose(GoLiveAction action);

    // The driver's reports. Each returns the next step.
    GoLiveStep saveFinished(bool ok, const std::string& error = {});
    GoLiveStep taskStopped(bool ok, const std::string& error = {});
    GoLiveStep viewSet(bool ok, const std::string& error = {});
    void entered();

    // The sheet, from the latest facts. Empty unless the sheet is up or a step is in flight.
    [[nodiscard]] std::vector<GoLiveRow> rows() const;
    [[nodiscard]] bool canConfirm() const; // Prompting and no blocker
    [[nodiscard]] bool hasBlocker() const;
    // True when Stop and undo would rewrite a show that is already on an output (RF4: "the audience may see a stall").
    [[nodiscard]] bool undoMayStallAudience() const;

    [[nodiscard]] GoLiveState state() const { return state_; }
    // ADR-3444: what the show is to react to (true: the live input); no value for a project with no song.
    [[nodiscard]] std::optional<bool> reactsToInput() const;
    [[nodiscard]] bool waiting() const { return waiting_; }
    [[nodiscard]] bool alreadyLive() const { return alreadyLive_; }
    [[nodiscard]] const std::string& refusal() const { return refusal_; }
    [[nodiscard]] bool busy() const; // a step is in flight: the sheet's buttons are off
    [[nodiscard]] bool finished() const; // Done, Refused or Cancelled

private:
    [[nodiscard]] GoLiveStep proceed(); // Confirm, or the auto-proceed after a Wait
    void refuse(std::string why);

    GoLiveState state_ = GoLiveState::Idle;
    GoLiveFacts facts_;
    std::optional<bool> pickedInput_; // ADR-3444: pressed on this sheet
    bool unsavedOk_ = false;  // Go live unsaved, or a save that succeeded
    bool savedHere_ = false;  // the gate's own save succeeded (the facts may still read dirty for a poll)
    bool waiting_ = false;
    bool stopping_ = false; // a stop was accepted and the task has not ended yet (it ends, and undoes, in its own time)
    bool alreadyLive_ = false;
    std::string saveError_;
    std::string stopError_;
    std::string refusal_;
};

} // namespace avgen::ui::studio
