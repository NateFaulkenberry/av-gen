#pragma once

// The Create workspace (ADR-2278, ADR-2360; the create-layout design note, D8): the agent workspace's frame, drawn
// into the `ws/create` dock tree the shell keeps alive.
//
//   ┌ [Iteration 3 · Working] Setting the fog's density   Orchestrator working     [Stop] [Approve] [Reject] [Details] ┐
//   │ (the limit banner, while an iteration is paused)                                                               │
//   ├─ thread ─────────────────────────────────────────┬─ Results ──────────────────────────────── [Everything v] ──┤
//   │ ITERATION 2 ── Done                               │ ITERATION 3                                                │
//   │ (Y) You  4 min ago                                │ [thumb] [thumb]                                            │
//   │     Make the fog breathe with the bass            │ ITERATION 2                                                │
//   │ [!] parameter.set failed ...                      │ [thumb]                                                    │
//   │            Recovered.                             │ OTHER RESULTS                                              │
//   │ (O) Orchestrator  3 min ago                       │ [thumb]                                                    │
//   │     I added two groups ...                        │                                                            │
//   │ 2 messages waiting for the orchestrator           │                                                            │
//   │ [@ Message the orchestrator          (X) (Send) ] │                                                            │
//   └───────────────────────────────────────────────────┴────────────────────────────────────────────────────────────┘
//                                                       Details (a drawer over the right): Steps, What changed, Undo
//
// Every engine fact comes from the control plane's task and its outcome, the journal, and `output.list`; nothing here
// computes one. Send, Stop, Undo iteration and Details are commands in the registry (`create.*`), so the buttons, the
// palette and Cmd+Enter answer the same way. Undo iteration runs the registry's Edit > Undo: it is one Cmd+Z, offered
// only while the iteration is the newest edit (`taskUndoState`).
//
// `update` runs every frame, whichever workspace is showing: it keeps the journal and the store's `agents` projection
// current, sends the waiting messages when their turn comes, and resets the workspace when the project generation
// moves (the thread, the results, the composer, the waiting messages and the control plane's finished history).

#include "ui/shell/commands.hpp"
#include "ui/kit/text_flow.hpp"
#include "ui/workspace/disk_watch.hpp"
#include "ui/workspace/result_links_logic.hpp"
#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_results_logic.hpp"
#include "ui/workspace/create_thread_logic.hpp"
#include "ui/workspace/create_usage_logic.hpp"
#include "ui/workspace/result_viewer.hpp"
#include "ui/workspace/review_driver.hpp"
#include "ui/workspace/notes_panel.hpp"

#include "ui/edit/pointer_editor.hpp"
#include <imgui.h>

#include <array>
#include <chrono>
#include <deque>
#include <atomic>
#include <filesystem>
#include <future>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace avgen::ai {
class ControlPlane;
} // namespace avgen::ai

namespace avgen::app {
class EditSystem;
} // namespace avgen::app

namespace avgen::ui::session {
class SessionClient;
} // namespace avgen::ui::session

namespace avgen::ui::kit {
class ImageCache;
class TextureSink;
} // namespace avgen::ui::kit

namespace avgen::ui::workspace {

class CreateWorkspace {
public:
    // Installed once by the host; all outlive the workspace.
    ai::ControlPlane* plane = nullptr; // null: this build or session has no assistant
    app::EditSystem* edits = nullptr;
    studio::StudioStore* store = nullptr;
    shell::CommandRegistry* commands = nullptr;
    session::SessionClient* client = nullptr; // the operator session: `output.list` for the Results
    kit::ImageCache* images = nullptr;        // the kit's one image cache: the result thumbnails
    kit::ImageCache* viewerImages = nullptr;  // C1: a cache with large slots for the result viewer's pictures
    // ADR-2730: makes the texture a clip plays through (null: clips show a placeholder).
    std::function<std::unique_ptr<kit::TextureSink>()> clipSink;
    std::function<shell::GateContext()> gates; // the shell's gate context, now
    std::uint64_t cleanups = 0; // clean-ups that removed files (ADR-3385): the results are listed again when it moves
    std::function<void()> openSettings;        // Settings, on the assistant's section
    // C1 (ADR-2281): the change-set card's node rows. `nodeExists` asks the live scene (rows for a node that is gone read
    // as removed); `revealNode` selects the node in the store's one selection and switches to Inspect.
    std::function<bool(const std::string& node)> nodeExists;
    // Inspect's 3D notes (set by the application): whether Inspect's viewport is showing, what is under a point of it,
    // where a world point is on it, how to bring a place into view, and whether the clean view hides marks.
    std::function<bool()> sceneMode;
    std::function<std::optional<SceneHit>(double u, double v)> sceneAt;
    std::function<std::optional<std::array<double, 2>>(const std::array<double, 3>& world)> sceneProject;
    std::function<void(const std::array<double, 3>& world, const std::string& node)> frameScene;
    std::function<bool()> hideMarks;
    std::function<void(const std::string& node)> revealNode;
    // E-13: a change row's Open button. `nodeIndex` is a node's place in the scene document's node list (the pointer
    // table works in indexes); `openInInspect` opens Inspect on the editor the table names.
    std::function<std::optional<std::size_t>(const std::string& node)> nodeIndex;
    std::function<void(const edit::EditorTarget& target)> openInInspect;
    // C0.3: the Claude accounts (C0.1's model), for the limit banner's "Switch to <label> and resume" and the labels.
    std::function<std::vector<AccountChoice>()> accounts;
    std::function<bool(const std::string& id)> chooseAccount; // makes it the active account; true when it is now
    // ADR-3400: Gemini beside Claude. `chooseAssistant` says why it could not ("" when it is now the one in use).
    std::function<AssistantFacts()> assistantFacts;
    std::function<std::string(ai::AssistantKind)> chooseAssistant;
    std::function<void()> signInGemini;

    // C1 notes (ADR-2277 amendment): what the notes need from Studio. `openNote` is D1's hook (ADR-2368): the note's node,
    // opened in Inspect. `pickViewport` asks the viewport's id target for the node under (u, v) of the picture; Studio
    // answers through `notes().viewportPicked`.
    std::function<void(const std::string& node)> openNote;
    std::function<void(double seconds)> seekTo;
    std::function<double()> playhead;
    std::function<std::string()> selectedNode;
    std::function<void(double u, double v)> pickViewport;
    // The result viewer's "Reveal in Finder": the host shows the file's folder (Studio's own reveal; a seam for the E2E).
    std::function<void(const std::filesystem::path& file)> reveal;
    // The native multi-file picker (Application): calls back with every path chosen, none on Cancel.
    std::function<void(std::function<void(std::vector<std::string>)>)> pickFiles;
    // ADR-3423: the clipboard, for Cmd+V in the message box; null: text only, as ImGui pastes it.
    platform::Pasteboard* pasteboard = nullptr;
    // ADR-3425: whether the agents can work on the open project, asked each frame; unset: they can.
    std::function<AgentAccess()> agentAccess;
    std::function<void()> importOutside; // Overview's "Import all"
    // Moves when the world is replaced (a project opened or made). Save As does not move it, so what is in the message box
    // stays there for the copy.
    std::function<std::uint64_t()> worldGeneration;
    std::function<int()> renderWidth; // the project's render width, for the review set's pictures

    explicit CreateWorkspace(std::string runToken);

    // Adds the `create.*` commands. Call once, after the shell's own table.
    void registerCommands();
    // Every frame, whichever workspace shows (`CreateModel::update`).
    void update();
    // ADR-3414: the open project's folder was renamed or moved: what is open stays open.
    void projectMoved(const FolderMove& move);
    // The workspace body, into the shell's `ws/create` dock node.
    void draw(ImGuiID dockspace, bool rebuildLayout);

    // ADR-2367: "Ask the art agent" from Inspect. Puts `reference` (what is being asked about: a node, its asset id,
    // the authoring source) at the head of the composer's draft and focuses it; the person writes the request and
    // sends it. Nothing is sent from here.
    void compose(const std::string& reference);

    // Actions (the commands and the banner run these).
    void send();
    // Studio is closing: a note still being written is saved on its picture.
    void keepDrafts() { notes_.keepDrafts(); }
    void stop();
    void undoIteration();
    void toggleDetails() { detailsOpen_ = !detailsOpen_; }
    // C1: the next iteration, carrying the open notes (and the words in the message box, if any) in its briefing.
    void switchAndResume(const std::string& accountId);
    void resumePaused();
    // U-4 (ADR-2391): a Held task's card. `answerDecision` is the engine's, with the option's id; `resumeHeld` after a
    // show ends; `stopHeld` keeps what the iteration did or undoes it.
    void answerDecision(const std::string& decisionId, const std::string& option);
    void resumeHeld();
    void stopHeld(bool keepChanges);
    void stopPaused(bool keepChanges);

    // `--capture-ui-open` (a capture photographs these): "create-details", "create-filter:<everything|stills|clips|
    // iteration>", "create-send:<text>" (sent as the person's message when no iteration runs; in order). False when
    // `what` is not one of them.
    bool captureOpen(const std::string& what);

    [[nodiscard]] const CreateModel& model() const { return model_; }
    // A result named in the chat, clicked: what a click on its card does, and the list is scrolled to it.
    void showResult(const std::string& job, bool compare = false);
    // The linked and crossed-out words the thread drew last frame (for the real-input tests).
    [[nodiscard]] const std::vector<kit::FlowDrawnWord>& drawnLinks() const { return drawnLinks_; }
    // For a test or a benchmark: an `output.list` answer to show instead of asking the session.
    void showOutputs(nlohmann::json outputs) {
        outputs_ = std::move(outputs);
        ++outputsRevision_;
        outputsKnown_ = true;
        outputsFed_ = true;
    }
    // C1: the result viewer. The notes draw over its images through `viewer().overlay` (result_viewer.hpp).
    [[nodiscard]] ResultViewer& viewer() { return viewer_; }
    [[nodiscard]] CreateModel& model() { return model_; }
    [[nodiscard]] NotesController& notes() { return notes_; }

    // ADR-2520: what the acceptance demos (`--ui-script c2demo|journey`) read and do, as the person would. The composer's
    // text as typed; the Results as the rail groups them; Details opened on What changed with an agent's chip; the
    // status line under the composer; an iteration's outcome as Details shows it; every delegation row opened.
    void setDraft(const std::string& text);
    [[nodiscard]] std::string draft() const { return draft_; }
    [[nodiscard]] std::vector<ResultGroup> results() const { return resultGroups(ResultFilter::Everything); } // a copy
    void showChanges(const std::string& role) {
        detailsOpen_ = true;
        changesFilter_ = role;
    }
    void closeDetails() { detailsOpen_ = false; }
    void openDetails() { detailsOpen_ = true; }
    [[nodiscard]] bool detailsOpen() const { return detailsOpen_; }
    // The last frame Details drew its turning mark in (the Studio E2E reads it).
    [[nodiscard]] int detailsBusyFrame() const { return detailsBusyFrame_; }
    // How many delegation cards in the thread are unfolded now (the Studio E2E reads it).
    [[nodiscard]] std::size_t openDelegationCount() const { return expanded_.size(); }
    // What has been made again since the start (ADR-3374): none of these moves over frames in which nothing changed.
    struct FrameWork {
        std::uint64_t threads = 0;  // the thread's rows
        std::uint64_t headers = 0;  // the header's state
        std::uint64_t results = 0;  // the result groups
        std::uint64_t agents = 0;   // the store's agent lines
        std::uint64_t looks = 0;    // looks at the disk from the frame
    };
    [[nodiscard]] FrameWork frameWork() const {
        return {threadCache_.builds(), headerBuilds_, groupBuilds_, model_.agentProjections(), watch_.looksHere()};
    }
    // For a test: looks at the watched files now, as the watch's own thread does about once a second.
    void lookAtDiskNow() { watch_.lookNow(); }
    // The thread's rows as drawn (for the E2E suite), and whether a row (a delegation or a tool's failure) is open.
    [[nodiscard]] std::vector<ThreadRow> threadRows() const;
    [[nodiscard]] bool rowOpen(const std::string& key) const { return expanded_.contains(key); }
    [[nodiscard]] const std::string& statusLine() const { return status_; }
    // The thread's scroll and the composer box's height, as last drawn (the Studio E2E reads them).
    [[nodiscard]] float threadScrollY() const { return threadScrollY_; }
    [[nodiscard]] float threadScrollMax() const { return threadScrollMax_; }
    // The Results rail's cards whose thumbnails were on screen last frame, each with whether its picture was drawn (the
    // Studio E2E reads it), and the rail's scroll; resetResultsScroll puts the rail back at the top.
    [[nodiscard]] const std::map<std::string, bool>& thumbsDrawn() const { return thumbsDrawn_; }
    [[nodiscard]] float resultsScrollY() const { return resultsScrollY_; }
    void resetResultsScroll() { resultsScrollReset_ = true; }
    // Every notice line the thread carries (an account switch, a model or effort change), for a test.
    [[nodiscard]] std::vector<std::string> noticeLines() const {
        std::vector<std::string> out;
        for (const auto& [id, lines] : notices_) {
            out.insert(out.end(), lines.begin(), lines.end());
        }
        return out;
    }
    [[nodiscard]] float composerBoxHeightNow() const { return composerShownH_; } // as last drawn
    // ADR-3425: what the line above the message box says now ("": no line).
    [[nodiscard]] std::string accessLine() const;

    // Files attached to the next message. A model or audio file goes in through the project's import tools (assets/models,
    // audio); anything else is copied into the project's references/. Each shows as a chip until the message is sent.
    // False when nothing could be attached (no project folder yet).
    bool attachFiles(const std::vector<std::string>& paths);
    // ADR-3423: what the clipboard holds is attached, when that is a picture or picture files. False: it is for the
    // message box as text.
    bool pasteAttachment();
    // Edit > Paste while Create shows: a picture is attached, words are added to the message. False: the clipboard has
    // neither.
    bool pasteFromMenu();
    // Whether a dropped file would be taken as an attachment: a project with a folder is open.
    [[nodiscard]] bool canAttach() const;
    // The chips, as project-relative paths (empty while a file is still being imported or unpacked). An attached archive
    // (ADR-3088) is its references/ copy; it is unpacked into references/<name>/ and the orchestrator is told the files.
    [[nodiscard]] std::vector<std::string> attachments() const;
    [[nodiscard]] std::optional<app::JournalOutcome> outcomeOf(const Iteration& it) const;
    void expandDelegations(bool on) { expandAll_ = on; }

private:
    [[nodiscard]] ComposerFacts composerFacts() const {
        ComposerFacts f = model_.composerFacts(!draft_.empty() || !attached_.empty());
        f.openNotes += notes_.draftsWithWords();
        return f;
    }
    [[nodiscard]] std::string sendBody() const; // the draft with the attached files named
    // ADR-3271: before Send, the open drawings' marked pictures are written and named in the briefing; false when a
    // picture could not be made (the drawings still go, without it).
    void prepareDrawings(BriefingFacts& facts);
    // Undo steps for drawings that were sent, or whose result is gone, are taken out of the history (no dead steps).
    void pruneDrawingUndo(const std::set<std::string>* presentJobs);
    struct Pill { // where an attachment is drawn, from the first one's corner
        ImVec2 at;
        float width = 0.0f;
        std::string text;
    };
    [[nodiscard]] std::vector<Pill> attachmentPills(float width) const;
    void drawAttachments(ImVec2 at, const std::vector<Pill>& pills);
    [[nodiscard]] float composerTextHeight(bool most = false) const; // `most`: the tallest it gets
    void drawComposerLine(const ComposerFacts& facts);
    void drawAccessLine();
    [[nodiscard]] float accessLineHeight() const;
    // The same world under another name (Save As): the words and the attached files go with it.
    void carryComposer();
    void removeAttachment(std::size_t index);
    [[nodiscard]] const Iteration* selected() const;
    [[nodiscard]] std::string accountLabel(const std::string& id) const;
    [[nodiscard]] std::optional<claude::Pause> currentPause() const;
    void buildLayout(ImGuiID dockspace);
    void refreshResults(std::chrono::steady_clock::time_point now);

    void drawHeader(const LimitBanner& banner);
    void drawBanner(const LimitBanner& banner);
    void drawThreadRegion();
    void drawThread(float height);
    void drawRow(const ThreadRow& row, float width);
    // Text an assistant wrote, with the results it names as links. `rich`: headings, lists and code.
    void assistantText(const std::string& key, const std::string& text, float width, bool rich, bool partial,
                       const std::string* whole, ImU32 colour);
    void refreshResultNames();
    ResultNames resultNames_;
    std::uint64_t namesFor_ = ~std::uint64_t{0}; // `groupBuilds_` when they were made
    std::set<std::string> seenFiles_;            // every file a result of this project has had while it was open
    struct LinkedText {
        std::size_t text = 0;
        std::uint64_t names = 0;
        bool partial = false;
        bool any = false;
        std::vector<kit::FlowBlock> blocks;
    };
    std::vector<std::filesystem::path> formerFolders_; // where the project was while it was open, before each rename
    std::map<std::string, LinkedText> linked_; // by row key
    std::vector<kit::FlowDrawnWord> drawnLinks_;
    std::string scrollToJob_; // the card the list goes to when it is next drawn
    void drawHeldCard(const ThreadRow& row, float width);
    void drawDelegationRow(const ThreadRow& row, float width); // ADR-2420
    void nameIterationEdits();
    void drawComposer();
    // ADR-2451: the weekly guard. True when the message may go now; false when the prompt is up instead.
    [[nodiscard]] bool weeklyGuardAllows(bool revision);
    void drawWeeklyGuard();
    void drawResults();
    void drawResultsMenu(const std::string& whyNoReview);
    void drawCard(const ResultCard& card, float width);
    // The groups for a filter, kept between frames: made again only when what they are made from changed.
    [[nodiscard]] const std::vector<ResultGroup>& resultGroups(ResultFilter filter) const;
    mutable std::array<ResultGroupCache, 4> groupCaches_;
    std::uint64_t outputsRevision_ = 0; // bumps whenever outputs_ is replaced or cleared
    bool outputsFed_ = false;            // `showOutputs`: nothing is asked of the session
    struct Height {
        float width = 0.0f;
        float height = 0.0f;
        bool measured = false;
    };
    // What the groups are made from, as counters: while they stand still the groups are the last ones (ADR-3374).
    struct ResultsStamp {
        std::uint64_t log = 0, tasks = 0, outputs = 0, journal = 0, disk = 0, jobs = 0;
        std::int64_t minute = 0; // "today" moves on by itself
        friend bool operator==(const ResultsStamp&, const ResultsStamp&) = default;
    };
    mutable std::array<ResultsStamp, 4> groupStamps_;
    mutable std::array<const std::vector<ResultGroup>*, 4> groupsNow_{};
    mutable std::uint64_t groupBuilds_ = 0;
    mutable DiskWatch watch_; // the preview files and reference pictures, looked at off the frame
    std::uint64_t viewingFor_ = 0; // `groupBuilds_` when `viewing_` and the undo steps were last worked out
    bool viewing_ = false;
    ThreadStamp threadStamp() const;
    mutable ThreadCache threadCache_;
    std::vector<Height*> rowHeights_; // the thread's rows' entries in `heights_`, for the rows of `rowHeightsFor_`
    std::uint64_t rowHeightsFor_ = 0;
    struct HeaderKey {
        ThreadStamp stamp;
        bool plane = false, configured = false, projectOpen = false, paused = false;
        std::string reason, account;
        friend bool operator==(const HeaderKey&, const HeaderKey&) = default;
    };
    HeaderKey headerKey_;
    HeaderState header_;
    std::uint64_t headerBuilds_ = 0;
    void drawDetails(ImGuiID dockspace);
    void drawDetailsHead(const Iteration* it);
    void drawDetailsBody(const Iteration& it);
    void drawNotConfigured(bool compact);
    void drawAssistantStep(const ComposerFacts& facts); // ADR-3400: in the message box's place
    float stepH_ = 0.0f;   // its content's height, last frame
    float stepMax_ = 0.0f; // what it may take of the column
    void drawSteps(const Iteration& it);
    void drawChanges(const Iteration& it);
    [[nodiscard]] UsageSummary usageOf(const Iteration& it) const; // ADR-2450: Details > Usage
    void drawUsage(const UsageSummary& u);

    CreateModel model_;
    NotesController notes_;
    std::uint64_t seenResets_ = 0;
    AgentAccess access_;
    std::optional<std::uint64_t> seenWorld_;
    std::map<std::string, std::size_t> outsideDismissed_; // by project file: the count that was put away
    // Panel-local state, cleared on a project reset.
    std::string selectedId_; // the iteration Details shows; empty: the newest
    std::string draft_; // as typed or pasted, however long (the field grows it through a resize callback)
    bool noteFocus_ = false;       // a note was entered: the message box takes the keyboard once Enter is up
    int noteEnterSeen_ = -1;       // `NotesController::enteredAt` already acted on
    bool cursorToEnd_ = false;     // the message box's cursor goes to the end of what is in it
    bool focusComposer_ = false;
    std::string menuPaste_;       // words from Edit > Paste, put in the box when it is next drawn
    bool endEdit_ = false;        // the box's words were changed from outside: its own copy of them is let go
    bool pictureKeyHeld_ = false; // Cmd+V pasted a picture and V is still down: its repeats are not text
    bool detailsOpen_ = false;
    int detailsBusyFrame_ = -1;
    std::string status_;
    // ADR-3088: an archive being unpacked off the main thread. `cancel` stops it; the result is taken once `ready`.
    struct Unpacking {
        std::filesystem::path project; // the folder it unpacks into, for the paths it names
        const char* doing = " (unpacking)";
        std::atomic<bool> cancel{false};
        std::future<Result<UnpackedReference>> result;
    };
    struct Attached {
        std::string name;                // what the chip says
        std::string relative;            // project-relative, "/" separators; empty while an import runs
        std::filesystem::path copy;      // a references/ copy this chip made (removing the chip removes it)
        std::filesystem::path unpacked;  // ADR-3088: the references/<name>/ folder this chip unpacked (removed with it)
        std::string told;                // ADR-3088: what the orchestrator is told instead of `relative` (an archive's files)
        std::shared_ptr<Unpacking> unpacking; // while the archive is unpacked
        std::uint64_t id = 0;
    };
    // Finished unpackings are taken into their chips (or, for a chip removed meanwhile, deleted). Once a frame.
    void pollUnpacking();
    std::vector<Attached> attached_;
    std::vector<std::shared_ptr<Unpacking>> abandoned_; // unpackings whose chip went: their result is deleted when ready
    std::uint64_t nextAttachId_ = 1;
    // ADR-2451: the weekly guard's prompt ("" = none), what it holds back, and Send anyway's one-shot pass.
    std::string weeklyPrompt_;
    bool weeklyPromptRevision_ = false;
    bool weeklyPass_ = false;
    std::optional<double> captureWeekly_; // `--capture-ui-open create-weekly:<0..1>`: a reading in place of Claude Code's
    bool scriptGuard_ = false;            // ... and the message that meets it
    // Iterations whose edit in the history has been named "Iteration N: ..." (the Undo menu says which).
    std::set<std::string> labelled_;
    ThreadNotices notices_;
    std::vector<std::string> pendingConfigNotices_; // taken from the plane, waiting for an iteration to say them on
    // ADR-2420: the delegation rows the person opened (by row key), and Details > Steps' agent filter ("" = All).
    std::set<std::string> expanded_;
    bool expandAll_ = false; // `--capture-ui-open create-expand`: a capture opens every delegation row
    std::string stepsFilter_;
    bool allSteps_ = false; // Details > Steps lists them all, not only the newest
    std::string changesFilter_; // ADR-2450: What changed' agent chip ("" = All)
    std::deque<std::string> scriptedSends_;
    ResultFilter filter_ = ResultFilter::Everything;
    ResultViewer viewer_;
    ReviewDriver reviewDriver_;
    std::optional<ViewMode> captureMode_; // `--capture-ui-open create-viewer:<mode>`, applied once the pair is chosen
    int scriptNoteViewerStep_ = 0;
    bool scriptNoteViewer_ = false; // a capture: pin notes on the pictures the viewer shows
    bool scriptNoteInline_ = false; // a capture: a mark on A with its field open and words half typed (ADR-2650)

    // The thread's row heights, by row key, at the width they were measured (or estimated) at.
    std::map<std::string, Height> heights_;
    std::size_t rowsSeen_ = 0;
    bool followThread_ = false;     // the person just sent: the thread goes to the bottom whatever it was doing
    float threadScrollY_ = 0.0f;    // as last drawn (a test reads these)
    float threadScrollMax_ = 0.0f;
    std::map<std::string, bool> thumbsDrawn_;
    std::map<std::string, bool> thumbsNow_;
    float resultsScrollY_ = 0.0f;
    bool resultsScrollReset_ = false;
    // The message box: its text's height as last laid out, and the height of all that is round the text.
    float draftTextH_ = 0.0f;
    float composerShownH_ = 0.0f;
    float composerRest_ = 80.0f;

    // The Results' last `output.list`.
    nlohmann::json outputs_;
    std::string outputsError_;
    bool outputsPending_ = false;
    bool outputsKnown_ = false;
    ResultsPoll resultsPoll_;

    // The header region (the dock node above the two regions), kept to its content: the banner comes and goes.
    ImGuiID headerNode_ = 0;
    float headerH_ = 0.0f; // the header's height, as last drawn
};

} // namespace avgen::ui::workspace
