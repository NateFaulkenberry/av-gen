#pragma once

// `StudioStore`: the state the whole of Studio shares (ADR-2268; plan section 7.2, ratified from A4 section 7.1).
//
// One object, on the UI thread only. The access layer and Studio's controllers write it through the update functions
// below; panels read it and dispatch commands. Data and update functions only: no ImGui, no engine, no Session calls.
//
// | slice         | written by                                   | rule                                               |
// |---------------|----------------------------------------------|----------------------------------------------------|
// | session       | applyInfo (the InfoPoller's view)            | the only source of "dirty" and "which project"     |
// | show          | applyInfo; setPerformanceMode (Perform, A5)  | never inferred from the transport                  |
// | jobs          | applyJobs (JobFeed)                          | held and paused are states, not failures           |
// | availability  | applyInfo -> AvailabilityCache               | rebuilt when show/project/revisions move, not per frame |
// | notifications | notify()                                     | anyone may raise one                               |
// | workspace     | the shell; A3 owns the selection's meaning   | per project: reset when the project generation moves |
// | agents        | setAgentTasks (the control plane, A2)        | a projection; A2 owns the model                    |
// | prefs         | the preferences loader                       | per person, never in the project                   |
//
// Panel-local state (scroll, expansion, filters, edit buffers before commit, hover, pending call handles) stays in
// the panel.
//
// THE selection (orchestrator decision O6): `workspace.project.selection` is the one `SceneSelection` (today's
// `ui::Selection`: node, light and camera refs, the last one primary), and `workspace.project.subject` the one
// `InspectedSubject`. A3 moves the three legacy selection stores onto them in Phase B.

#include "core/project_folder.hpp"
#include "ui/session/availability.hpp"
#include "ui/session/job_feed.hpp"
#include "ui/session/views.hpp"
#include "ui/shell/workspaces.hpp"
#include "ui/ui_logic.hpp"
#include "ui/world_edit.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::studio {

using Clock = std::chrono::steady_clock;

// ---- session -----------------------------------------------------------------------------------------------------

struct SessionSlice {
    bool known = false;               // a session.info has arrived
    session::ProjectView project;     // {state, file, folder, writable, hasComposition}
    session::RevisionsView revisions; // dirty = revisions.dirty, nothing else
    std::optional<session::TransactionView> transaction; // the operator session's open one (a gesture)
    std::string timePolicy;           // effective
    double renderTime = 0.0;
    int apiLevel = 0;
    // Moves whenever another project is open: a different file, or the engine's own project generation (the same
    // file opened again). Everything keyed per project resets on it.
    std::uint64_t generation = 0;
    [[nodiscard]] bool projectOpen() const { return project.open(); }
    [[nodiscard]] bool dirty() const { return revisions.dirty; }
};

// ---- show --------------------------------------------------------------------------------------------------------

struct ShowSlice {
    bool active = false;
    std::vector<std::string> reasons; // verbatim
    std::optional<double> remainingSeconds;
    std::optional<session::GpuLockView> gpuLock;
    bool performanceMode = false; // set by the Perform controller (A5); a reason once SHOW merges
};

// ---- jobs --------------------------------------------------------------------------------------------------------

struct JobsSlice {
    std::vector<session::JobEntry> jobs;
    std::size_t unfinished = 0;
    std::optional<session::JobEntry> headline; // what the status bar shows
};

// ---- notifications -----------------------------------------------------------------------------------------------

enum class Severity : std::uint8_t { Info, Success, Warning, Error };

struct Notification {
    std::uint64_t id = 0;
    Severity severity = Severity::Info;
    std::string title;
    std::string body;
    std::string source;       // "Render", "Assistant", "Project": who raised it
    std::string actionCommand; // a command id the notification offers ("Open result"), or empty
    std::string secondCommand; // another, beside it
    bool toast = true;        // shown as a toast as well as in the centre
    bool overShow = false;    // ... even in Perform: the answer to something the person just asked for
    bool read = false;
    Clock::time_point raised{};
    Clock::time_point toastUntil{};
};

struct NotificationsSlice {
    static constexpr std::size_t kHistory = 200;
    static constexpr std::chrono::milliseconds kToastFor{6000};
    static constexpr std::size_t kMaxToasts = 3;
    std::deque<Notification> history; // newest last, at most kHistory
    std::uint64_t nextId = 1;
    [[nodiscard]] std::size_t unread() const;
    // Toasts still showing at `now`, newest last, at most kMaxToasts.
    [[nodiscard]] std::vector<const Notification*> toasts(Clock::time_point now) const;
};

// ---- workspace ---------------------------------------------------------------------------------------------------

// What the inspector is showing (A3 section 4.3): a scene ref, an asset, a stem or a result.
//
// `Element` (ADR-2364) is a thing INSIDE the flattened scene that the legacy World panel lists and inspects but that
// is not a selectable ref: a procedural object, a field, a spline, an SDF, a particle system, a material, the
// environment or the film camera. `element` names the kind ("procedural", "field", "spline", "sdf", "particles",
// "material", "environment", "camera") and `id` the object. It retires with the World panel's Overview (Phase G).
struct InspectedSubject {
    enum class Kind : std::uint8_t { None, Scene, Element, Asset, Stem, Result };
    Kind kind = Kind::None;
    SelectionRef ref;    // Scene
    std::string id;      // Element (its name), Asset (asset id), Stem (stem key), Result (A2's result id)
    std::string element; // Element: which kind of element
    friend bool operator==(const InspectedSubject&, const InspectedSubject&) = default;
    [[nodiscard]] bool empty() const { return kind == Kind::None; }
};

enum class ViewChoice : std::uint8_t { Full, Draft }; // the Draft/Full switch (Draft arrives with E47)

// Everything the workspaces share about the open project. Reset when the project generation moves.
//
// `selection` is THE scene selection (ADR-2364): the world editor holds a reference to this object and writes it in
// place, as do the viewport pick, the legacy World panel and Inspect. It is never replaced (a reset clears it), so the
// references stay valid for the store's lifetime.
struct ProjectWorkspaceState {
    Selection selection; // THE scene selection
    InspectedSubject subject;
    ViewChoice view = ViewChoice::Full;
    std::uint64_t selectionVersion = 0; // bumps on every selection or subject change, for subscribers
};

struct WorkspaceSlice {
    shell::WorkspaceId current = shell::WorkspaceId::Home;
    // No project file, but Studio is working on unsaved content: a command-line `--audio` or scene run, a ui-script,
    // or the person chose to continue without a project (Q-N2: labelled "Scratch: not saved"). Only Advanced may be
    // entered then; every other workspace needs a project.
    bool scratch = false;
    std::optional<shell::WorkspaceId> leftForPerform; // where Perform returns to
    std::uint64_t generation = 0;                     // the project generation `project` belongs to
    ProjectWorkspaceState project;
};

// ---- agents (A2 owns the model) ----------------------------------------------------------------------------------

// ADR-2450 (C2 plan 5.2): one agent's line in the status bar's tooltip, copied from the control plane's ledger and the task's
// steps. The orchestrator is the first line; a delegated agent has one when it was handed work this iteration.
struct AgentLine {
    std::string role;   // "avgen", "art", "engine"
    std::string label;  // "Orchestrator", "Art", "Engine"
    std::string step;   // the tool it is on ("blender.run"); "" when it names none
    double seconds = 0.0; // how long the running agent has worked (a delegation: since it began)
    bool running = false;
    bool finished = false;  // a delegated agent that has ended
    bool waiting = false;   // the orchestrator, while an agent works for it
    int toolCalls = 0;
    std::uint64_t tokens = 0; // in + out
    std::string model;
};

struct AgentTask {
    std::string id;
    std::string label; // the request, short
    std::string state; // "working", "awaiting decision", "held", "done", "rolled back", ...
    std::string agent; // "Orchestrator", "Art", "Engine"
    int needsYou = 0;
    // Set by the control plane's projection (A2): the task has ended, however it ended (done, rolled back, failed,
    // cancelled, rejected, declined). The state's words are for people; this is what code decides with.
    bool finished = false;
    // C1 (the one-writer guard and the status bar's agent item): what the task is doing, as a value code decides with.
    // Working is the default so a projection that does not say keeps the guard on (the safe side). A state this build
    // does not know is Held or Working, never Deciding.
    enum class Phase : std::uint8_t {
        Working,  // running: it holds the writer
        Paused,   // a usage limit, a sign-in or an error: its transaction is still open, so it still holds the writer
        Held,     // waiting on a decision about a call (U-4): its transaction is open, so it holds the writer
        Deciding, // a plan waits for the person: nothing has changed, nobody holds the writer
    };
    Phase phase = Phase::Working;
    // F-10 (ADR-2417): the task is Held because a show runs (not because a decision is open). Perform says so in one
    // line; resuming is Create's, after the person has left.
    bool heldForShow = false;
    std::string step; // the step it is on ("scene.set_parameter"), empty when the task does not say
    // ADR-2450: who is doing what, orchestrator first; only when an agent was delegated to (else empty).
    std::vector<AgentLine> lines;
    // ADR-2450: the share of the weekly limit this iteration has spent so far, in percentage points, when Claude Code's
    // weekly reports before and now are both known.
    std::optional<double> weeklyShare;
    std::string assistant = "Claude"; // ADR-3400: whose task it is, by name
    // The task can change the project, so the person's own edits are refused until it ends or is stopped.
    [[nodiscard]] bool holdsWriter() const { return !finished && phase != Phase::Deciding; }
};

struct AgentsSlice {
    std::vector<AgentTask> tasks;
    [[nodiscard]] const AgentTask* active() const; // the first not finished
    [[nodiscard]] const AgentTask* writer() const; // the first that holds the writer (the one-writer guard)
    [[nodiscard]] int needsYou() const;
};

// ---- prefs -------------------------------------------------------------------------------------------------------

enum class ThemeChoice : std::uint8_t { Dark, Light };
enum class Density : std::uint8_t { Compact, Comfortable };

struct PrefsSlice {
    ThemeChoice theme = ThemeChoice::Dark;
    Density density = Density::Compact;
    float interfaceScale = 1.0f;
    bool manualOnly = false; // agents off: Create leaves the bar
    std::vector<std::filesystem::path> recentProjects;
    std::map<std::string, shell::WorkspaceId> lastWorkspaceByProject; // keyed by project file path
};

// ---- the store ---------------------------------------------------------------------------------------------------

class StudioStore {
public:
    SessionSlice session;
    ShowSlice show;
    JobsSlice jobs;
    session::AvailabilityCache availability;
    NotificationsSlice notifications;
    WorkspaceSlice workspace;
    AgentsSlice agents;
    PrefsSlice prefs;
    // Which parameters the World panel's Inspector and Edit's Exposed parameters list show. One choice, so the two
    // never disagree; Advanced shows every parameter.
    ui::AuthoringLayer authoringLayer = ui::AuthoringLayer::Advanced;

    // A new session.info (the poller's). Updates session, show and availability; moves the generation when another
    // project is open, which resets the per-project workspace state. Returns true when the generation moved.
    bool applyInfo(const session::SessionInfoView& info);
    // ADR-3414: the open project's folder was renamed or moved and the engine works there: the same project, so nothing of
    // the session is reset.
    void projectMoved(const FolderMove& move);
    // The engine's own project generation (Engine::projectGeneration), read once a frame by Studio: catches the same
    // file opened again, which session.info cannot. Returns true when the generation moved.
    bool noteEngineGeneration(std::uint64_t engineGeneration);
    // The same project loaded again (a take was played): the generation moved and nothing was switched.
    void adoptEngineGeneration(std::uint64_t engineGeneration) { engineGeneration_ = engineGeneration; }
    void applyJobs(const session::JobFeed& feed);
    void setAgentTasks(std::vector<AgentTask> tasks) { agents.tasks = std::move(tasks); }
    // Mirrors the host's performance mode (the Perform controller, app/live_mode.hpp, is the only caller). Never infers it.
    void setPerformanceMode(bool on) {
        if (show.performanceMode != on) {
            show.performanceMode = on;
            bump();
        }
    }

    // Notifications. `notify` returns the id; a toast shows for kToastFor from `now`.
    std::uint64_t notify(Notification n, Clock::time_point now);
    void dismissToast(std::uint64_t id);
    void markAllRead();
    void clearNotifications();

    // Workspace. `setWorkspace` refuses Home while a project is open and a project workspace while none is, and
    // remembers the project's last workspace (prefs). Entering Perform records where to come back to; leaving it is
    // refused while performance mode is on (the Perform controller turns it off first).
    bool setWorkspace(shell::WorkspaceId id);
    // Scratch mode (see WorkspaceSlice::scratch). Turning it off while no project is open returns Home.
    void setScratch(bool on);
    // Told on every workspace change with a project open: (project file, workspace). A1 binds it to the person's
    // preferences (RecentFiles::setLastWorkspace); the store keeps its own copy in `prefs` either way.
    std::function<void(const std::string& projectFile, shell::WorkspaceId)> onWorkspaceChanged;
    // The one selection and subject. Each bumps `selectionVersion`.
    void select(std::vector<SelectionRef> refs);
    void addToSelection(SelectionRef ref);
    void toggleSelected(SelectionRef ref);
    void clearSelection();
    // Selecting in the scene makes the primary ref the subject (A3 4.3); opening an asset sets the subject only.
    void inspect(InspectedSubject subject);
    // ADR-2364: a publisher that writes `workspace.project.selection` directly (the world editor, an undo restoring a
    // selection) is caught up here: when the selection's version moved since the store last looked, the subject
    // follows it as `select` would have made it. Called at the top of every frame and by every reader that must see
    // this frame's selection (Inspect, the legacy World panel). Returns true when it changed anything.
    bool syncSelection();
    void setView(ViewChoice v) { workspace.project.view = v; }

    // Bumps on every change through the functions above, for a cheap "did anything change" check.
    [[nodiscard]] std::uint64_t version() const { return version_; }

private:
    void resetProjectState();
    void bump() { ++version_; }
    void selectionChanged();

    std::uint64_t version_ = 0;
    std::optional<FolderMove> movedLast_; // until the session's own view has the new place
    std::optional<std::uint64_t> engineGeneration_;
    std::uint64_t seenSelection_ = 0; // the selection's version the subject was last derived from
};

} // namespace avgen::ui::studio
