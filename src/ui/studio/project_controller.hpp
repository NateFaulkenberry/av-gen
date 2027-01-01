#pragma once

// Studio's project experience, bound to the operator session (ADR-2272). ImGui-free.
//
// The controller is the one place a project is created, opened, saved, closed or imported into from the new Studio
// surfaces (Home, the sheets, the banners, Overview). It runs the pure flows of project_flows.hpp over the operator
// session's SessionClient -- it IS their ProjectPort -- and turns what comes back into the shared state:
//   - a Session call: `client.call(id, args, {.onDone})`, the result converted to a CallOutcome;
//   - a question: held in `pendingAsk()` until the sheet answers it (`answer`);
//   - the end: Recent (`RecentFiles::opened`), the landing rule (store.workspace), the Open-failed sheet or a
//     failure sheet, notifications, and the host hooks (Application's own bookkeeping for a project that became
//     current, the outputs written before a save).
// It also derives the application state each frame (`appState`), builds Home's model (`home`), and remembers the
// workspace each project was left in.
//
// Lifetimes: the client's completions run on the UI thread at a frame start; every continuation holds a weak token,
// so a completion that arrives after the controller is gone does nothing.

#include "app/recent_files.hpp"
#include "app/save_ticket.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/app_state.hpp"
#include "ui/studio/home_model.hpp"
#include "ui/studio/project_assets.hpp"
#include "ui/studio/project_flows.hpp"
#include "ui/studio/store.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::studio {

struct ProjectHooks {
    // A project became the current one through a Session call (opened, created, saved as): Application's own
    // bookkeeping for that (render settings, outputs, the title, the dirty-attribution window).
    std::function<void(const std::filesystem::path&)> becameCurrent;
    // Before project.save / project.save_as: write Studio's own project-owned state into the engine (the outputs).
    std::function<void()> beforeWrite;
    // The person's Save is written off the frame: asked for just before `project.save`, and then the save in flight
    // (null when it was written at once).
    std::function<void()> saveOffFrame;
    std::function<std::shared_ptr<const app::SaveTicket>()> saveInFlight;
    // Whether the project has unsaved changes right now, read from the engine: the session info trails a save by a poll.
    std::function<bool()> dirtyNow;
    // "Describe it now": the description goes to Create's composer (A2). Optional.
    std::function<void(const std::string&)> initialPrompt;
    // Who else could have closed the project ("the assistant" while it has a task), or "" when nobody else did.
    std::function<std::string()> otherActor;
    // Whether a show is running right now, read from the engine itself. The session info that the gates read trails
    // a show's end by up to a poll period (250 ms), and a save pressed in that moment would be refused. Optional.
    std::function<bool()> showActiveNow;
    // The open project's load warnings and unresolved references, as project.open reports them, for a project made
    // current outside the controller (the legacy menus, --project): its degraded banner. Optional.
    std::function<OpenRecord()> currentOpenRecord;
    // ADR-3500: what is off in the open project because it came from someone else (empty for the person's own), and the
    // person's yes to all of one kind: "" when it is in place, otherwise why not. Never a Session call: a tool may not.
    std::function<std::vector<LeftOut>()> leftOut;
    std::function<std::string(const std::string& kind)> allowLeftOut;
    // ADR-3414: what to say when the open project's folder was renamed, moved or deleted, or "". Optional.
    std::function<std::string()> projectGone;
    // ADR-3414: goes on with the open project in its new place, when it was renamed or moved and is certainly the same one.
    struct Followed {
        std::optional<FolderMove> move; // it does so from now on
        std::string waits;              // it will, when this is so ("the render ends")
    };
    std::function<Followed()> followProject;
    // Seconds since the Unix epoch.
    std::function<std::int64_t()> now;
    // Whether a recent project's file is there, without waiting for the disk (a drive may take seconds to answer). Unset:
    // it is looked up at once.
    std::function<app::RecentPresence(const app::RecentEntry&)> presence;
    // The person found a recent project in another place, or took one off the list. Optional.
    std::function<void(const std::filesystem::path& from, const std::filesystem::path& to)> recentMoved;
    std::function<void(const std::filesystem::path&)> recentRemoved;
    // Does a path exist (Studio's own check before a create). Defaults to std::filesystem::exists.
    ExistsProbe exists;
    // ADR-2662: the folder the person chose for a new project (New Project, Save As, Save a Copy) is granted to the
    // operator session before the flow writes there; ADR-2666: so is the folder of a project the person opens. "" = granted; otherwise why not. Unset: nothing to grant (a test
    // whose session already holds the folder).
    std::function<std::string(const std::filesystem::path&)> allowFolder;
    // ADR-3072: before project.open, the project is prepared on a worker while Studio keeps running the open project;
    // `then` issues the call once it is ready. Its argument says the open project was changed while the new one
    // prepared, and the call is then made with ifDirty "refuse" (never a silent discard of that change). Unset: the
    // call goes at once, as before.
    std::function<void(const std::filesystem::path&, std::function<void(bool changedMeanwhile)>)> prepareOpen;
    // The prepare's stage, for the Opening surface ("" when none). Optional.
    std::function<std::string()> openingStage;
    // ADR-3351: the recovery copy to offer when `file` is opened ("" when there is none), making the opened copy the
    // session's project, and keeping a copy the person passed over. Optional.
    std::function<std::filesystem::path(const std::filesystem::path&)> recoveryFor;
    // ADR-3418: the version that saved `file`, when it is newer than this one; else "". Optional.
    std::function<std::string(const std::filesystem::path&)> newerVersionOf;
    std::function<void(const std::filesystem::path&)> adoptRecovered;
    std::function<void(const std::filesystem::path& project, const std::filesystem::path& copy)> setAside;
};

// There is no projects folder (owner, 2026-12-13; ADR-2660): every new project names its own location.
struct ProjectSettings {
    std::filesystem::path home; // the person's home folder (for ~)
    bool manualOnly = false;
};

class ProjectController {
public:
    ProjectController(session::SessionClient& client, StudioStore& store, app::RecentFiles& recent,
                      std::vector<std::filesystem::path> exampleFiles, ProjectSettings settings, ProjectHooks hooks);
    ~ProjectController();
    ProjectController(const ProjectController&) = delete;
    ProjectController& operator=(const ProjectController&) = delete;

    // ---- requests (false: another flow is running, or the action is refused now; see appState()'s gates) ----
    bool newProject(NewProjectRequest request);
    bool open(const std::filesystem::path& given, bool example = false); // a project file, a package or a project folder
    bool openRecent(const std::filesystem::path& file);
    // ADR-3412: a project that arrived from outside Studio (Finder, the Dock icon, a drop on the window). It goes the way
    // File > Open goes, behind the same gates; what is refused says why, in a toast. `refused` is a reason of the app's
    // own (a take is playing), or empty.
    enum class Handed : std::uint8_t { Opening, AlreadyOpen, Refused };
    Handed openHanded(const std::filesystem::path& given, const std::string& refused = {});
    // Whether a project may be replaced now; if not, says so in a toast that names what was not opened.
    bool mayOpen(const std::filesystem::path& given, const std::string& refused = {});
    // ADR-3351: offers the copy of a project that was never saved, found at start-up.
    bool offerNeverSaved(const std::filesystem::path& copy);
    bool close();
    bool save();
    // A save was asked for and did not happen: says why, in a toast (also over a show).
    void sayNotSaved();
    // What `autosave` did. Started: a save is under way. Later: nothing now, ask again (another flow is running, a show
    // is live, or the store's unsaved flag has not caught up with the engine's yet). Never: this project is not saved on
    // its own (no file, not writable, an example); no question is asked and nothing is written.
    enum class Autosave : std::uint8_t { Started, Later, Never };
    // The save Studio makes when a Create request ends: the project's own file, as Save does, but never a question and
    // never a dialog. It is not offered for a project without a file (nothing to save to: its unsaved marker stays), for
    // an example (Save asks where to keep a copy) or for a folder that cannot be written (Save asks the same).
    Autosave autosave();
    // `location` is the folder the person chose; the project becomes <location>/<name>/<name>.json.
    bool saveAs(const std::filesystem::path& location, const std::string& name);
    bool importFiles(ImportRequest request);
    bool check(const std::filesystem::path& given);
    // "Check again" on the degraded banner: project.refresh_assets re-reads every reference (ADR-2208). Read-only, so
    // it is allowed while a flow runs; false when one is already in flight or no project is open.
    bool refreshAssets();
    // Overview's "Outside this project": copy the files into the project and point it at the copies
    // (project.localize_assets). `files` empty is every one. One undoable change, left unsaved. False while another
    // repair is in flight or no project is open.
    bool importOutside(std::vector<std::string> files);
    // A Fix button: project.apply_fix for one id from project.list_fixes. One undoable change, left unsaved.
    bool applyFix(const std::string& id);
    // ADR-3500: Allow on one of the rows about a project that came from someone else. False when it may not be now.
    bool allowLeftOut(const std::string& kind);
    // ADR-3203: the person's own writing of the creative direction. `setDirection` is what was typed into a box, committed
    // when the person leaves it (empty clears it); `keepDirection` is Keep on a draft. Each is one undoable change, left
    // unsaved. False when no project is open.
    bool setDirection(const std::string& field, std::string text);
    bool keepDirection(const std::string& field);
    // ADR-3371: Remove on an entry of Overview's Approved list. False when no project is open.
    bool withdrawApproval(const std::string& id);
    [[nodiscard]] int directionCallsInFlight() const { return directionInFlight_; }
    // Which project typed-but-uncommitted text belongs to. It stays the same when Save As gives the open project another
    // file, and changes when another project is opened or made, so text is neither lost nor written into the wrong one.
    [[nodiscard]] std::uint64_t documentId();
    [[nodiscard]] bool repairing() const { return repairInFlight_; }
    [[nodiscard]] bool refreshingAssets() const { return refreshInFlight_; }
    // Recent's Locate and Remove (Studio preferences; no Session call).
    bool locate(const std::filesystem::path& from, const std::filesystem::path& to);
    bool removeRecent(const std::filesystem::path& file);

    // ---- the person's answers ----
    [[nodiscard]] const std::optional<Ask>& pendingAsk() const { return ask_; }
    void answer(Answer a);
    // The sheet to show for the last flow that failed (the Open-failed sheet is the OpenFailed kind).
    [[nodiscard]] const std::optional<FlowFailure>& failure() const { return failure_; }
    void dismissFailure();
    // project.validate's result from "Check this project", until dismissed.
    [[nodiscard]] const nlohmann::json& checkResult() const { return check_; }
    void dismissCheck() { check_ = nullptr; }
    // A flow ended "choose another name": the New-project (or Save-a-copy) sheet should open again.
    [[nodiscard]] bool takeReopenSheet();
    // ---- landing (the shell lands; A1 owns the rules) ----
    // A project this controller just created: hand it to StudioShell::pendingLanding before the shell draws.
    [[nodiscard]] std::optional<shell::WorkspaceId> takeLanding();
    // The rule for every other landing (plan section 3), for StudioShell::landing.setRule.
    [[nodiscard]] shell::LandingRule landingRule();
    void dismissDegraded() { degradedDismissed_ = true; }
    void dismissArrived() { arrivedDismissed_ = true; }
    void dismissClosedNotice() { closedBy_.reset(); }

    // ---- each frame ----
    void service();
    [[nodiscard]] bool busy() const { return runner_.busy(); }
    // The person's Save is being written. Close, open, new and another save asked for now are kept, and carried out
    // when it has finished; a save that fails drops them and says why.
    [[nodiscard]] bool saving() const { return writing_.ticket != nullptr; }
    [[nodiscard]] AppState appState(bool compiling = false) const;
    // ADR-3414: the project is gone from where it was opened and AV Gen goes on in its new place when this is so ("": not).
    [[nodiscard]] const std::string& followsWhen() const { return followsWhen_; }
    [[nodiscard]] HomeModel home() const;
    [[nodiscard]] const ProjectSettings& settings() const { return settings_; }
    void setManualOnly(bool on);
    // The folder New Project and Save As show first: the one holding the most recently opened project's folder (the
    // way a macOS save panel starts where you last were), or empty when Recent has nothing that still exists. It is
    // never a setting and nothing is created there without the person pressing Create.
    [[nodiscard]] std::filesystem::path suggestedLocation() const;
    [[nodiscard]] const nlohmann::json& projectState() const { return projectState_; } // project.get_state, cached
    [[nodiscard]] bool isExample(const std::filesystem::path& file) const;

private:
    class Port;
    friend class Port;

    bool start(std::unique_ptr<ProjectFlow> flow, const char* what);
    void finished(const FlowStep& step);
    void landOn(const std::filesystem::path& file, bool created);
    void workspaceChanged(const std::string& file, shell::WorkspaceId id);
    [[nodiscard]] SessionFacts sessionFacts() const;
    // The project file of what was handed over; none (with the Open-failed sheet set) when there is none in it.
    [[nodiscard]] std::optional<std::filesystem::path> projectAt(const std::filesystem::path& given);
    // Grants `folder` through hooks_.allowFolder; false (with the failure sheet set) when it is refused.
    bool allow(const std::filesystem::path& folder, const char* what);
    // ADR-2666: grants the folder of a project the person opens (not an example); false (Open-failed sheet) if refused.
    bool allowOpen(const std::filesystem::path& file);
    [[nodiscard]] StudioFacts studioFacts() const;

    session::SessionClient* client_;
    StudioStore* store_;
    app::RecentFiles* recent_;
    std::vector<std::filesystem::path> exampleFiles_;
    ProjectSettings settings_;
    ProjectHooks hooks_;
    std::shared_ptr<bool> alive_;
    struct Writing {
        std::shared_ptr<const app::SaveTicket> ticket;
        std::function<void(CallOutcome)> done; // the flow's, told when the files are there
        CallOutcome outcome;
        std::function<void()> then;
    };
    Writing writing_;
    // True when `request` was kept for after the save in flight.
    bool keepForAfterSave(std::function<void()> request);
    void serviceWriting();
    std::unique_ptr<Port> port_;
    FlowRunner runner_;

    [[nodiscard]] bool refuseSave(); // during a show or another action: says so, true when refused
    void sayOnce(std::string text);
    // Whether the project is where it was, and AV Gen's following it when it is not.
    void lookForProject();
    std::string followsWhen_;
    bool toldGone_ = false; // that the project's folder is gone, said once
    Clock::time_point askedGone_{};
    bool toldWaiting_ = false; // "saves when the show stops", said once
    std::string running_;                  // what the current flow is ("open", "save", ...)
    std::optional<std::string> openingName_;
    std::optional<Ask> ask_;
    std::function<void(Answer)> answerTo_;
    std::optional<FlowFailure> failure_;
    std::optional<OpenRecord> lastOpen_;
    nlohmann::json check_ = nullptr;
    bool reopenSheet_ = false;
    bool degradedDismissed_ = false;
    bool arrivedDismissed_ = false;
    std::vector<LeftOut> leftOut_; // as of this frame
    std::string allowing_;         // the kind allowed, until the next frame starts
    void serviceAllowed();
    std::optional<std::string> closedBy_;
    bool closingOurselves_ = false;
    bool wasOpen_ = false;
    std::string lastFile_;      // the project the store last reported
    std::string expectedFile_;  // a project our own flow just made current, until the store reports it
    std::optional<shell::WorkspaceId> landing_; // where a project this controller created lands
    nlohmann::json assetReport_ = nullptr; // project.refresh_assets's last answer, for assetKey_'s project revision
    std::uint64_t assetKey_ = 0;
    bool refreshInFlight_ = false;
    bool repairInFlight_ = false;
    int directionInFlight_ = 0;
    std::uint64_t documentId_ = 1;
    std::string documentFile_;
    std::string savedTo_; // the file the last save wrote
    bool writeDirection(nlohmann::json args);
    bool repair(const session::ToolId& tool, nlohmann::json args, const char* failedTitle);
    [[nodiscard]] std::uint64_t revisionKey() const;
    nlohmann::json projectState_ = nullptr;
    std::uint64_t stateKey_ = 0; // generation x revisions the cached project.get_state belongs to
    bool stateInFlight_ = false;
};

// session.info as JSON, from the store's slices: the shape deriveAppState reads.
[[nodiscard]] nlohmann::json infoJsonFromStore(const StudioStore& store);

} // namespace avgen::ui::studio
