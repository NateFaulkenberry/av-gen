#pragma once

// Studio's project flows as pure state machines (ADR-2272; plan §5.1, A1 §4.1 J1/J5). ImGui-free, Session-free.
//
// A flow never calls anything. It answers each event with the next `FlowStep`: a Session call to make, a question to
// put to the person, a Studio-owned host action, or the end (done, failed, cancelled). Whoever drives it -- the
// `FlowRunner` below over a `ProjectPort` -- performs the step and feeds the answer back. In this build the port is
// bound by tests; in the Studio it binds to the shell's Session access layer (SessionClient), so every lifecycle
// effect is a Session call on the operator session and there is one place that decides what a "New project" does.
//
// Flows here:
//   NewProjectFlow   -- a folder <location>/<Name>/ holding <Name>.json, its scene and (once the engine makes it)
//                       its own assets/. Starting points: empty, an example (open it, then save_as into the new
//                       folder), or "describe it now" (empty, landing in Create with the description). Optional music.
//   OpenFlow         -- the close gate, then project.open. A failure is the Open-failed sheet over what was there.
//   CloseFlow        -- the close gate, then back to Home.
//   SaveFlow         -- Save, with the example's first-save question and the read-only refusal.
//   SaveAsFlow       -- Save As into a new project folder.
//   ImportFlow       -- copy files INTO the open project (never an open; see project_assets.hpp).
//   CheckProjectFlow -- project.validate on a file (the Open-failed sheet's "Check this project").
//
// This build binds to API level 2 (main): no `ifDirty`/`ifExists` guards, no `project.close`. So the close gate is
// Studio's own (`ui::UnsavedChangesGate`), an existing project folder is refused before any call (`main`'s save_as
// overwrites without asking), and Close is the Studio host's own reset of the session.

#include "ui/session/tool_id.hpp"
#include "ui/studio/tool_outcome.hpp"
#include "ui/unsaved_changes.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::studio {

// ---- the steps a flow asks for ----------------------------------------------------------------------------------

// The tool is a generated id (ADR-2261): a flow never spells a tool name, so a retired or misspelt tool is a
// compile error.
struct ToolCall {
    session::ToolId tool;
    nlohmann::json arguments = nlohmann::json::object();
};

// What only the Studio host can do (not a Session tool).
enum class HostAction : std::uint8_t {
    // Back to no project: until API level 3's project.close, Studio resets its own session (Engine::newProject),
    // which is what File > New did. The engine then reports project.state "none", and Studio shows Home.
    ClearSession,
};

enum class AskKind : std::uint8_t {
    UnsavedChanges,   // Save / Don't save / Cancel, before a project is replaced or closed
    ProjectExists,    // the new project's folder already holds a project: Open it / Choose another name
    ExampleFirstSave, // the first save of an example opened in place: Save into the example / Save a copy
    ReadOnlySave,     // the folder cannot be written: Save a copy / Cancel
    ReplaceMusic,     // the project has music already: Replace it / Import as a stem / Cancel
};
[[nodiscard]] const char* askKindName(AskKind kind);

enum class Choice : std::uint8_t {
    Save,
    DontSave,
    Cancel,
    OpenExisting,
    ChooseAnotherName,
    SaveIntoExample,
    SaveACopy,
    Replace,
    AsStem,
};
[[nodiscard]] const char* choiceName(Choice choice);

struct Ask {
    AskKind kind = AskKind::UnsavedChanges;
    std::string title;
    std::string body;
    std::vector<Choice> choices; // the first is the default (Return)
    std::filesystem::path path;  // the file the question is about, when there is one
};

struct Answer {
    Choice choice = Choice::Cancel;
    // SaveACopy: the new project's folder, picked by the person (the Save-a-copy sheet). Empty = they cancelled it.
    std::filesystem::path target;
};

enum class FailureKind : std::uint8_t {
    InvalidRequest, // the sheet's own validation (a bad name, no location)
    SaveFailed,     // the save the close gate or Save asked for
    CreateFailed,   // project.create (or the example's save_as) refused
    OpenFailed,     // project.open refused: the Open-failed sheet
    ImportFailed,   // every file of an import was refused
    CheckFailed,    // project.validate itself failed
    CloseFailed,    // the host could not return to no project
};
[[nodiscard]] const char* failureKindName(FailureKind kind);

struct FlowFailure {
    FailureKind kind = FailureKind::InvalidRequest;
    std::string title;           // the sheet's heading: "Couldn't open Tide Garden"
    ToolError error;             // code, message, recovery, details
    std::filesystem::path path;  // the file or folder it is about
    bool previousLost = false;   // an open failed after the old project was gone (ADR-2164): Home underneath
};

// The workspace ids the landing rule answers with. The shell's registry (A4) owns the workspaces; these are their ids.
inline constexpr const char* kWorkspaceOverview = "overview";
inline constexpr const char* kWorkspaceCreate = "create";
inline constexpr const char* kWorkspaceInspect = "inspect";
inline constexpr const char* kWorkspaceEdit = "edit";
inline constexpr const char* kWorkspaceRender = "render";
inline constexpr const char* kWorkspaceAdvanced = "advanced";

struct FlowDone {
    std::filesystem::path file;   // the project now open ("" after a close)
    std::filesystem::path folder;
    bool home = false;            // the flow ended with no project (Close)
    bool created = false;         // a new project: the landing rule sends it to Create (Edit when manual-only)
    bool example = false;         // an example opened in place
    std::optional<std::string> initialPrompt; // "describe it now": handed to Create's composer
    std::vector<std::string> warnings;         // project.open's warnings (the degraded banner)
    nlohmann::json unresolved = nullptr;       // project.open's unresolved[] (ADR-2164)
    std::vector<std::string> notices;          // non-fatal: "the music was not imported: ..."
    std::vector<nlohmann::json> imported;      // ImportFlow: each import's result
    std::vector<FlowFailure> refused;          // ImportFlow: the files that were not imported
    nlohmann::json findings = nullptr;         // CheckProjectFlow: project.validate's result
};

enum class StepKind : std::uint8_t { Call, Ask, Host, Done, Failed, Cancelled };
[[nodiscard]] const char* stepKindName(StepKind kind);

struct FlowStep {
    StepKind kind = StepKind::Cancelled;
    ToolCall call;
    Ask ask;
    HostAction host = HostAction::ClearSession;
    FlowDone done;
    FlowFailure failure;
    // Cancelled: why, for the sheet ("" = the person cancelled; "chooseAnotherName" = back to the New-project sheet).
    std::string cancelReason;

    [[nodiscard]] bool finished() const {
        return kind == StepKind::Done || kind == StepKind::Failed || kind == StepKind::Cancelled;
    }
};

// ---- a flow ------------------------------------------------------------------------------------------------------

class ProjectFlow {
public:
    virtual ~ProjectFlow() = default;
    virtual FlowStep start() = 0;
    // The answer to the last Call (or Host) step.
    virtual FlowStep onCall(const CallOutcome& outcome) = 0;
    // The answer to the last Ask step.
    virtual FlowStep onAnswer(const Answer& answer) = 0;
};

// What the flows need to know about the session when they start, read from session.info by the caller.
struct SessionFacts {
    bool projectOpen = false;
    bool dirty = false;
    bool hasAudio = false;
    std::string projectName; // for "Save changes to <name>?"
};

// ---- New project ------------------------------------------------------------------------------------------------

enum class StartingPoint : std::uint8_t { Empty, FromExample, Describe };

struct NewProjectRequest {
    std::string name;                 // "Tide Garden"
    std::filesystem::path location;   // the folder that will hold <Name>/ (default: defaultProjectsLocation)
    StartingPoint start = StartingPoint::Empty;
    std::filesystem::path example;    // FromExample: the example's project file
    std::string description;          // Describe: what the person typed
    std::filesystem::path music;      // optional: imported after the project exists
};

// `~/Documents/AV Gen`, or the folder the person chose in Settings.
[[nodiscard]] std::filesystem::path defaultProjectsLocation(const std::filesystem::path& home,
                                                            const std::filesystem::path& chosen = {});
// A project name's problem, or "" when it is usable as a folder and file name.
[[nodiscard]] std::string projectNameProblem(const std::string& name);
// The trimmed name.
[[nodiscard]] std::string cleanProjectName(const std::string& name);
// <location>/<Name>/<Name>.json
[[nodiscard]] std::filesystem::path projectFileFor(const std::filesystem::path& location, const std::string& name);

// Does a file or folder exist (Studio's own check; injected so the flows stay pure).
using ExistsProbe = std::function<bool(const std::filesystem::path&)>;

// Starting from an example needs a self-contained project.save_as (API level 3: the scene and assets copied into the
// new folder). On level 2 it writes only the project file, which would still point at the repository's example, so
// the surfaces offer "Open example" instead and say why.
inline constexpr bool kStartFromExampleAvailable = false;
inline constexpr const char* kStartFromExampleUnavailable =
    "Starting a project from an example needs the next engine update. Open the example instead, and save a copy.";

[[nodiscard]] std::unique_ptr<ProjectFlow> makeNewProjectFlow(NewProjectRequest request, SessionFacts session,
                                                             ExistsProbe exists);

// ---- Open, Close, Save, Save As, Check ---------------------------------------------------------------------------

struct OpenRequest {
    std::filesystem::path file;
    bool example = false; // opened in place from the examples catalogue
};
[[nodiscard]] std::unique_ptr<ProjectFlow> makeOpenFlow(OpenRequest request, SessionFacts session);
[[nodiscard]] std::unique_ptr<ProjectFlow> makeCloseFlow(SessionFacts session);

struct SaveRequest {
    // The open project is an example (the index's file). Every save in place asks, every time, and the answer is
    // never remembered (coordinator ruling on the ExampleInPlace grant, 2026-11-27).
    bool example = false;
    bool readOnly = false;          // session.info.project.writable == false
};
[[nodiscard]] std::unique_ptr<ProjectFlow> makeSaveFlow(SaveRequest request, ExistsProbe exists);
// Save As into a new project folder <location>/<Name>/ (the same naming as New project).
[[nodiscard]] std::unique_ptr<ProjectFlow> makeSaveAsFlow(std::filesystem::path location, std::string name,
                                                         ExistsProbe exists);
[[nodiscard]] std::unique_ptr<ProjectFlow> makeCheckProjectFlow(std::filesystem::path file);

// The Open-failed sheet's "Copy details": the file, the code, the message and the recovery, as plain text.
[[nodiscard]] std::string failureDetailsText(const FlowFailure& failure);

// ---- landing ------------------------------------------------------------------------------------------------------

struct LandingInput {
    bool created = false;                    // a project just made by New project
    bool manualOnly = false;                 // agents switched off in Settings: Create is not in the bar
    std::optional<std::string> lastWorkspace; // Studio preferences, by project path
    std::optional<std::string> returningFrom; // leaving Perform: the workspace the person left for it
};
// New -> Create (Edit when manual-only); back from Perform -> where they were; otherwise the project's last
// workspace, defaulting to Overview. A remembered Create in manual-only mode is Overview.
[[nodiscard]] std::string landingWorkspace(const LandingInput& input);

// ---- the driver ---------------------------------------------------------------------------------------------------

// What a flow's steps are performed through. Asynchronous: each answer may arrive on a later frame. Step 2 binds
// `call` to SessionClient (deferred calls on the operator session), `ask` to the shell's sheets, `host` to
// Application, and `finished` to the store and the notifications.
class ProjectPort {
public:
    virtual ~ProjectPort() = default;
    virtual void call(const ToolCall& call, std::function<void(CallOutcome)> done) = 0;
    virtual void ask(const Ask& ask, std::function<void(Answer)> done) = 0;
    virtual void host(HostAction action, std::function<void(CallOutcome)> done) = 0;
    virtual void finished(const FlowStep& last) = 0;
};

// Runs one flow at a time over a port. A second flow while one runs is refused (returns false), so a double click
// cannot stack two opens.
class FlowRunner {
public:
    explicit FlowRunner(ProjectPort& port) : port_(&port) {}
    bool run(std::unique_ptr<ProjectFlow> flow);
    [[nodiscard]] bool busy() const { return flow_ != nullptr; }

private:
    void advance(FlowStep step);

    ProjectPort* port_;
    std::shared_ptr<ProjectFlow> flow_;
    std::uint64_t generation_ = 0;
};

} // namespace avgen::ui::studio
