#pragma once

// The Studio E2E suite (ADR-2690..2693): `avgen --e2e <filter> --e2e-out <dir>`.
//
// Ordinary test scripts that use Studio as a person does. Each test is a list of steps; a step finds a control by the
// window it is in and the words on it (ui/e2e/item_registry.hpp), moves the pointer there, presses and releases, types,
// presses keys -- through the application's own input path (`Application::handleInputEvent`, the same function the
// OS's events go through) -- and then checks what actually happened: the workspace, the project on disk, the
// engine's document, the edit history, what the session says. A screenshot is evidence, never the verdict.
//
// While the suite runs, the physical mouse and keyboard are kept away from Studio (the owner may be using the
// machine), the OS file dialogs are answered by the test (platform::Window::scriptedDialog), and the suite never
// presses Go Live or opens an output.
//
// Every click is checked on the way down: the window and the item under the pointer must be the one aimed at, so an
// invisible overlay, a modal backdrop or a window drawn on top that takes the click fails the step and names what was
// there instead. Every test ends with no popup left open; every step's warnings and errors from the log are kept.
//
// The run writes report.md, report.json, the captures and the log into the output folder; the process exits 8 when a
// test failed, did not run, or passed while marked as a known defect (so the mark is taken off when the fix lands).

#include "app/contact_sound.hpp"
#include "ui/e2e/e2e_logic.hpp"
#include "ui/e2e/item_registry.hpp"

#include <nlohmann/json.hpp>

#include <utility>
#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

union SDL_Event;

namespace avgen::ui::studio {
class StudioStore;
}
namespace avgen::ui::shell {
class StudioShell;
}
namespace avgen::ui::workspace {
class CreateWorkspace;
}
namespace avgen::ui::inspect {
class InspectWorkspace;
}
namespace avgen::ui {
class SequencePanel;
class ControlPanel;
}

namespace avgen::app {

class Application;
class Engine;

namespace e2e {

using ui::e2e::Item;
using ui::e2e::Query;

enum class StepState : std::uint8_t { Running, Done, Failed, Skipped };
struct StepResult {
    StepState state = StepState::Running;
    std::string message;
    static StepResult running(std::string why = {}) { return {StepState::Running, std::move(why)}; }
    static StepResult done(std::string what = {}) { return {StepState::Done, std::move(what)}; }
    static StepResult fail(std::string why) { return {StepState::Failed, std::move(why)}; }
    static StepResult skip(std::string why) { return {StepState::Skipped, std::move(why)}; }
    [[nodiscard]] bool finished() const { return state != StepState::Running; }
};

class Driver;
using StepFn = std::function<StepResult(Driver&)>;

struct Step {
    std::string name;
    StepFn fn;
    double timeout = 10.0;   // seconds before a running step fails
    double budgetMs = 0.0;   // > 0: the step is timed and reported; over budget is a performance outlier
};

struct TestDef {
    std::string id;          // "nav.switch-every-workspace"
    std::string category;    // "nav"
    std::string title;
    std::string screen;      // for the report
    std::string component;
    std::string expected;
    std::vector<std::string> tags; // "smoke", "regress", "visual"
    std::string knownDefect; // a branch fixing a known defect: a failure is EXPECTED FAIL, a pass UNEXPECTED PASS
    std::vector<Step> steps;
    // Run after the verdict whether the test passed or failed (put back a layout the test changed). A cleanup step's
    // failure is logged, never the test's verdict.
    std::vector<Step> cleanup;
    bool keepPopups = false; // the test leaves a popup up on purpose (never, so far)
    bool home = false;       // runs in the Studio started at Home (no --project); the rest run with the fixture project
    bool handed = false;     // runs in the Studio that macOS starts with a double-clicked package (AVGEN_E2E_OPEN)
};

// Building tests: `T t("nav.x", "nav", "..."); t.click(...); t.check(...); out.push_back(t.take());`
class T {
public:
    T(std::string id, std::string category, std::string title);
    T& screen(std::string s);
    T& component(std::string c);
    T& expect(std::string e);
    T& tag(std::string tag);
    T& knownDefect(std::string branch);
    T& home(); // runs in the Home process
    T& handed(); // runs in the process started by a package
    T& step(std::string name, StepFn fn, double timeout = 10.0);
    T& timed(std::string name, StepFn fn, double budgetMs, double timeout = 10.0);
    T& cleanup(std::string name, StepFn fn, double timeout = 10.0);
    // Shorthands for the common steps.
    T& click(std::string name, Query q);
    T& rightClick(std::string name, Query q);
    T& doubleClick(std::string name, Query q);
    T& hover(std::string name, Query q);
    T& type(std::string name, Query q, std::string text, bool replace = true);
    T& key(std::string name, std::string chord); // "Escape", "Cmd+K", "Cmd+Shift+Z", "Tab", "Enter"
    T& waitFor(std::string name, std::function<bool(Driver&)> ok, std::string what, double timeout = 10.0);
    T& check(std::string name, std::function<std::optional<std::string>(Driver&)> problem);
    T& frames(std::string name, int n);
    T& capture(std::string name);
    [[nodiscard]] TestDef take() { return std::move(def_); }

private:
    TestDef def_;
};

// The tests, by category (app/e2e/tests_*.cpp).
[[nodiscard]] std::vector<TestDef> allTests();
// `avgen --e2e-list`: every test, its category and tags. `avgen --e2e-merge <dir>`: the report.json files under <dir>
// (one per Studio process the runner started) made into <dir>/report.md and report.json; exit 8 on any failure.
int runListCommand();
// `avgen --e2e-count <filter> <home|handed|project>`: how many tests the filter selects in that process (the runner skips a
// process with none).
int runCountCommand(const std::string& filter, const std::string& group);
[[nodiscard]] bool inGroup(const TestDef& t, const std::string& group);
int runMergeCommand(const std::filesystem::path& dir);

class Driver {
public:
    Driver(Application& app, std::string filter, std::filesystem::path outDir);
    ~Driver();

    // Once a frame, from the ui-script step (before the frame's input is polled).
    void step();
    // Between the backend's NewFrame and ImGui::NewFrame: re-asserts the scripted pointer.
    void afterBackendFrame();
    [[nodiscard]] bool done() const { return done_; }
    [[nodiscard]] int failures() const { return failures_; }
    [[nodiscard]] std::optional<std::filesystem::path> takeCapture();
    // True while the suite feeds an event (the application lets only those through to ImGui).
    [[nodiscard]] bool injecting() const { return injecting_; }

    // ---- what a step can do (each returns Running until its gesture is complete) ----
    StepResult click(const Query& q, int button = 0, int clicks = 1, bool checkHover = true);
    StepResult hover(const Query& q);
    StepResult clickAt(float x, float y, int button = 0, int clicks = 1);
    // A left click with Cmd held: Cmd goes down, the click, Cmd comes up (the Sequence panel's add-to-selection click).
    StepResult cmdClickAt(float x, float y);
    StepResult moveTo(float x, float y);
    StepResult type(const Query& q, const std::string& text, bool replace);
    StepResult typeText(const std::string& text); // into whatever has keyboard focus
    // A key held down for `frames` frames, then released (a fly key; Studio sees a press, the frames, a release).
    StepResult holdKey(const std::string& chord, int frames);
    // The same with the projection window as the one that has the keyboard.
    StepResult holdKeyInProjection(const std::string& chord, int frames);
    // The wheel (or a two-finger scroll) over (x, y): `notches` positive scrolls up (zooms in over the viewport).
    StepResult scroll(float x, float y, float notches, int events = 4);
    // A drag with the right button, as a person looks around.
    StepResult dragRight(float x0, float y0, float x1, float y1, int steps = 8);
    StepResult key(const std::string& chord);
    // A left drag with a key held through the press, the travel and the release (D + drag draws on a result).
    StepResult dragHeld(const std::string& chord, float x0, float y0, float x1, float y1, int steps = 8);
    // A drag with another button held (1 right, 2 middle).
    StepResult dragButton(int button, float x0, float y0, float x1, float y1, int steps = 8);
    StepResult drag(float x0, float y0, float x1, float y1, int steps = 8);
    // The same with Cmd held through the press, the travel (none when steps is 0: a click) and the release.
    StepResult cmdDrag(float x0, float y0, float x1, float y1, int steps = 8);
    // A file dragged from the desktop and dropped on the window: the OS's drop event, as SDL delivers it.
    StepResult dropFile(const std::filesystem::path& file);
    // The same event as macOS sends for a double click in Finder: it names no window (ADR-3412).
    StepResult openFromFinder(const std::filesystem::path& file);
    StepResult wait(int frames);
    StepResult resizeWindow(int w, int h);
    // Several of the above, one after another, inside one step.
    StepResult seq(const std::vector<StepFn>& parts);

    // ---- what a step can read ----
    [[nodiscard]] Application& app() { return app_; }
    // ADR-3342: the line about playing while the assistant works, as the status bar was given it and as Perform drew it.
    [[nodiscard]] std::string statusPlayingLine() const;
    [[nodiscard]] std::string performPlayingLine() const;
    // Studio's parts a test reads (the driver is the Application's friend; the tests are not).
    [[nodiscard]] ui::studio::StudioStore& store();
    [[nodiscard]] ui::shell::StudioShell& shell();
    [[nodiscard]] ui::workspace::CreateWorkspace* create();
    [[nodiscard]] ui::inspect::InspectWorkspace* inspect();
    // The Advanced layout's Sequence panel (its last drawn rows and strip), or null when there is no editor.
    [[nodiscard]] ui::SequencePanel* sequencePanel();
    // The live engine, for a cleanup that puts view state back (never for a verdict: those read the documents).
    [[nodiscard]] Engine* engine();
    // This machine's saved live audio input (Show setup's choice), for a case about who may open it. Scratch settings
    // only: a run has its own preferences folder.
    void setSavedAudioInput(const std::string& name);
    // ADR-3336: Studio's generated test signal as this machine's chosen input, opened the way Show setup opens one (no
    // device is in its list and none is touched); and both put back.
    [[nodiscard]] std::string openSyntheticInput(); // "" when it opened
    void closeSyntheticInput();
    // ADR-3335..3338: what is being recorded or watched, and the take the Render page has been given.
    struct TakeNow {
        bool recording = false;
        double countIn = 0.0;
        double seconds = 0.0;
        std::filesystem::path directory; // of the take being recorded, or the last one
        std::string watching;            // the take playing in Studio, "" when none
    };
    [[nodiscard]] TakeNow takeNow() const;
    [[nodiscard]] std::string renderTake() const;
    [[nodiscard]] ContactSoundPreview::State contactSounds() const; // ADR-3241
    [[nodiscard]] std::array<float, 2> clockFromSize() const; // the MIDI panel's "Clock from" box, zero before drawn
    // The edit history's undo stack, labels oldest first, and who made the newest entry ("" is the person).
    [[nodiscard]] std::vector<std::string> historyLabels() const;
    [[nodiscard]] std::string newestAuthor() const;
    // The Advanced layout's panels (Modulation's Routes list lives in it), or null when there is no editor.
    [[nodiscard]] ui::ControlPanel* advancedPanel();
    // The editor's one history: how many entries Cmd+Z can take back, and the newest one's words.
    [[nodiscard]] std::size_t undoDepth();
    [[nodiscard]] std::string undoLabel();
    // ADR-3063: frames the editor has drawn the world in, and whether it is not drawing it now (nothing shows it).
    [[nodiscard]] std::uint64_t worldFramesDrawn() const;
    [[nodiscard]] bool worldUnwatched() const;
    // A render job (the host's, any submitter) is running or ready to start, and whether the viewport is not drawing the
    // world for it (ADR-364).
    [[nodiscard]] bool renderJobInLoop() const;
    [[nodiscard]] bool worldSuspended() const;
    // A speed measurement: whether one is on, whether the world is held for it, and whether the last one had to share.
    [[nodiscard]] bool speedRunning() const;
    [[nodiscard]] bool worldPausedForSpeed() const;
    [[nodiscard]] bool lastSpeedRunShared() const;
    // The person's Save, written off the frame: whether one is being written, and holding the writing thread just before
    // it renames the files (with `fails` the write then fails with those words) until released.
    [[nodiscard]] bool saving() const;
    void holdSaves(std::string fails = {});
    void releaseSaves();
    // Whether the scene has a node of this name now (Inspect's scene list reads the same composition).
    [[nodiscard]] bool sceneHasNode(const std::string& name);
    // Settings opened the way a sheet's link opens it (ADR-2661's path; New Project has no such link today).
    void openSettingsFromSheet();
    // ADR-3351: switches autosave on for this run (a scripted run is otherwise never written) with this interval.
    void autosaveEvery(double seconds);
    // ADR-3385: the same for the automatic clean-up, which then starts after this many quiet seconds; 0 switches it off.
    void cleanUpAfter(double quietSeconds);
    [[nodiscard]] bool cleaningUp() const;
    [[nodiscard]] bool cleanupDue() const; // a round has ended and its clean-up has not been done
    [[nodiscard]] std::string cleanupPausedLine() const; // what Settings writes under the switch, "" when nothing
    [[nodiscard]] const ui::e2e::ItemRegistry& items() const { return ui::e2e::ItemRegistry::get(); }
    [[nodiscard]] const Item* find(const Query& q) const { return items().find(q); }
    [[nodiscard]] bool present(const Query& q) const { return find(q) != nullptr; }
    [[nodiscard]] bool windowOpen(const std::string& name) const;       // a window with this name was drawn last frame
    [[nodiscard]] std::string hoveredWindow() const;
    [[nodiscard]] std::string topWindow() const;                        // the front-most visible window
    [[nodiscard]] std::vector<std::string> openPopups() const;          // the popup stack, names
    [[nodiscard]] bool anyModal() const;
    [[nodiscard]] std::string workspace() const;                        // "create", "home", ...
    [[nodiscard]] bool projectOpen() const;
    // ADR-3072: Studio is showing its Opening surface, and the stage it names ("" when none).
    [[nodiscard]] bool opening() const;
    [[nodiscard]] std::string openingStage() const;
    [[nodiscard]] std::filesystem::path projectFile() const;
    [[nodiscard]] std::string problemText() const; // what the Problem sheet says, "" when there is none
    // A session tool, called as Studio's own session does (synchronously, on the host thread).
    [[nodiscard]] nlohmann::json callTool(const std::string& tool, const nlohmann::json& args = nlohmann::json::object(),
                                          std::string* error = nullptr);
    // The same, through the assistant's session: the one every Claude role's tool calls go through.
    [[nodiscard]] nlohmann::json callAssistantTool(const std::string& tool,
                                                   const nlohmann::json& args = nlohmann::json::object(),
                                                   std::string* error = nullptr);
    [[nodiscard]] std::vector<ui::e2e::ClipFinding> clipped(const std::string& window) const;
    [[nodiscard]] std::filesystem::path scratch() const { return scratch_; } // a folder this run owns
    [[nodiscard]] const std::filesystem::path& outDir() const { return outDir_; }
    [[nodiscard]] float windowWidth() const;
    [[nodiscard]] float windowHeight() const;
    // The viewport's eye and target now (the editor viewpoint, or the film's camera when it shows that).
    struct Pose {
        std::array<float, 3> eye{};
        std::array<float, 3> target{};
    };
    [[nodiscard]] Pose viewportPose() const;
    // The camera the newest frame was drawn through, whatever chose it.
    [[nodiscard]] Pose drawnPose() const;
    // The picture the world is drawn into, in texels: what outputs and the projector are given.
    [[nodiscard]] std::array<std::uint32_t, 2> liveTarget() const;
    [[nodiscard]] bool projecting() const;
    // Arranging this machine's choice (scratch settings): a 640x360 window on this screen, as with one display.
    void chooseWindowedProjection();
    // The longest time between two frames since the last reset, how many frames there were, and how many of them
    // took over 33 ms (two refreshes of a 60 Hz screen).
    void resetWorstFrame() {
        worstFrameMs_ = 0.0;
        timedFrames_ = 0;
        longFrames_ = 0;
    }
    [[nodiscard]] int timedFrames() const { return timedFrames_; }
    [[nodiscard]] int longFrames() const { return longFrames_; }
    [[nodiscard]] double worstFrameMs() const { return worstFrameMs_; }
    // The project's output frame (render width and height).
    [[nodiscard]] std::array<std::uint32_t, 2> outputFrame() const;
    // The transport as the engine has it (what the strip under the viewport drives).
    struct TransportNow {
        bool playing = false;
        double position = 0.0;
        double duration = 0.0;
        double rate = 1.0;
        bool loop = false;
    };
    [[nodiscard]] TransportNow transportNow() const;
    void setTransportRate(double rate);
    void setViewportPose(const Pose& pose); // the free viewpoint put here at once (a setup, not an input under test)
    // A scene node's bounding sphere (world space); ok is false for an unknown node.
    struct Sphere {
        bool ok = false;
        std::array<float, 3> centre{};
        float radius = 0.0f;
    };
    [[nodiscard]] Sphere nodeSphere(const std::string& name);
    // Where the node's centre is on screen (window points), if it is in front of the camera and inside the canvas.
    [[nodiscard]] std::optional<std::array<float, 2>> screenPointOf(const std::string& name);
    // A point on a move-gizmo axis arm of the current selection (where a press grabs the gizmo), or nullopt when none shows.
    [[nodiscard]] std::optional<std::array<float, 2>> gizmoHandlePoint();
    // A point in the picture where a click's pick lands on this node (nearest its centre), or nullopt.
    [[nodiscard]] std::optional<std::array<float, 2>> pickablePointOf(const std::string& name);
    // Sets a project parameter's base value the way a scripted edit would (a test arranging a project, not under test), and
    // starts or stops the transport.
    bool setProjectParam(const std::string& path, float value);
    void setPlaying(bool play);
    // An authored camera's pose and lens (what looking through it must show), by its outline name.
    struct RigPose {
        bool ok = false;
        std::array<float, 3> eye{};
        std::array<float, 3> target{};
        float fovDegrees = 0.0f;
    };
    [[nodiscard]] RigPose rigPose(const std::string& name);
    // What the viewport shows (not only what was chosen): "editor", "film" or "through:<name>"; and the lens.
    [[nodiscard]] std::string viewportMode();
    [[nodiscard]] float viewportFovDegrees();
    // Pixels that differ between two captures inside the canvas (the toolbar's own line and the tip excluded). -1 when a
    // capture cannot be read.
    [[nodiscard]] long canvasPixelsChanged(const std::filesystem::path& a, const std::filesystem::path& b);
    [[nodiscard]] bool cleanViewOn() const;
    // The world editor's tool as the viewport has it: "select", "move", "rotate", "scale" or "place".
    [[nodiscard]] std::string editorTool() const;
    void setEditorTool(const std::string& tool); // arranging a start state, not an input under test
    void setCleanView(bool on);
    // The canvas's preview mode as a saved preference sets it: "workspace", "outputFrame" or "outputPreview".
    void setPreviewMode(const std::string& name);
    // Inspect's 3D notes: the newest live note's world anchor, and where a world point is on the screen now.
    struct SceneNote {
        bool ok = false;
        std::string id;
        std::string node;
        std::array<double, 3> world{};
        int live = 0;
    };
    [[nodiscard]] SceneNote newestSceneNote();
    [[nodiscard]] std::optional<std::array<float, 2>> screenPointOfWorld(const std::array<double, 3>& world);
    [[nodiscard]] int noteMarksDrawn();
    // A clean slate for a notes case: the clean view off, every live note deleted.
    void clearNotes();
    // Arranging a viewport state a test starts from: "editor" (the free viewpoint) or "film" (the project's own camera).
    void setViewportMode(const std::string& mode);
    // What Studio does when a project has just been opened (selection, histories, the view choice's reset).
    void projectJustOpened();
    // The canvas's centre, window points (the viewport's own rectangle).
    [[nodiscard]] std::array<float, 2> canvasCentre() const;
    // What the canvas picture shows: mean brightness 0..1 and a hash of its pixels, read back from the world render.
    struct PictureStats {
        bool ok = false;
        double mean = 0.0;
        std::uint64_t hash = 0;
        std::uint32_t width = 0, height = 0;
    };
    [[nodiscard]] PictureStats pictureStats();
    // Log lines (warn and error) since the test began.
    [[nodiscard]] const std::vector<std::string>& logLines() const { return testLog_; }

    // ---- what a test can arrange ----
    // The next OS dialog's answer ("" = Cancel). Unset: the dialog is cancelled and the step that opened it is told.
    void answerNextDialog(std::string path) { dialogAnswers_.push_back(std::move(path)); }
    [[nodiscard]] int dialogsAsked() const { return dialogsAsked_; }
    // Scratch values a test's steps share.
    std::map<std::string, std::string> vars;
    double num(const std::string& k) const;
    void setNum(const std::string& k, double v) { vars[k] = std::to_string(v); }
    // A capture into the output folder ("nav-render.png"); compared with the local baseline when the run is visual.
    void capture(const std::string& name);
    void coverage(std::string screen, std::string kind, std::string label, std::string status);
    void timing(std::string what, double ms, int frames, double budgetMs, double worstFrameMs = -1.0);
    void note(const std::string& line); // into the test's reproduction steps
    [[nodiscard]] int phase() const { return phase_; }
    void setPhase(int p) { phase_ = p; }

private:
    struct Input {
        enum class Kind : std::uint8_t { Move, Down, Up, Key, Text, Wait, Wheel } kind = Kind::Wait;
        float x = 0, y = 0;
        int button = 0;
        int clicks = 1;
        int key = 0;      // SDL keycode
        int scancode = 0;
        int mods = 0;     // SDL_Keymod
        bool down = true;
        std::string text;
        std::uint32_t window = 0; // 0: the main window
        bool endOfFrame = false; // the last input this frame
    };
    void startTest();
    void finishTest(ui::e2e::Verdict v, const std::string& detail);
    void runCleanup();
    void nextTest();
    void runStep();
    void feed(const Input& in);
    void pushFrame(std::vector<Input> frame);
    bool hoverOk(const Item& target, std::string& why) const;
    StepResult gesture(const char* what);  // Running while the queue has input, Done once it is empty
    void writeReport();
    void settleBetweenTests();

    Application& app_;
    std::string filter_;
    std::filesystem::path outDir_;
    std::filesystem::path scratch_;
    std::vector<TestDef> tests_;
    std::size_t test_ = 0;
    std::size_t step_ = 0;
    int phase_ = 0;
    bool started_ = false;
    bool done_ = false;
    std::chrono::steady_clock::time_point lastFrameAt_{};
    double worstFrameMs_ = 0.0;
    int timedFrames_ = 0;
    int longFrames_ = 0;
    bool injecting_ = false;
    int failures_ = 0;
    int warmup_ = 0;
    int settle_ = 0;
    int settleEscapes_ = 0;
    bool closeSettings_ = false; // a failed test left Settings open: closed once its picture is taken
    bool testStarted_ = false; // startTest() ran for tests_[test_]
    bool cleaningUp_ = false;  // the verdict is in; tests_[test_].cleanup is running
    std::size_t cleanupStep_ = 0;
    std::uint64_t frames_ = 0;
    std::chrono::steady_clock::time_point runBegan_;
    std::chrono::steady_clock::time_point testBegan_;
    std::chrono::steady_clock::time_point stepBegan_;
    int stepFrames_ = 0;
    double stepWorstFrameMs_ = 0.0;
    std::deque<std::vector<Input>> queue_;
    float pointerX_ = -1.0f;
    float pointerY_ = -1.0f;
    bool pointerSet_ = false;
    int heldMods_ = 0;
    int homeW_ = 0; // the window's size when the run began (a test that resizes it is put back)
    int homeH_ = 0;
    std::deque<std::string> dialogAnswers_;
    std::string dropPath_; // the path a pushed drop event points at, until the window has read it
    int dialogsAsked_ = 0;
    std::vector<std::string> testLog_;
    std::vector<std::string> testSteps_;
    std::vector<std::string> testCaptures_;
    std::deque<std::filesystem::path> captures_;
    ui::e2e::Report report_;
    std::string stepWhy_; // the latest "still waiting because" a step gave
    struct LogTap;
    std::shared_ptr<LogTap> logTap_;
    bool visual_ = false;
    bool acceptBaselines_ = false;
    std::filesystem::path baselines_;
};

} // namespace e2e
} // namespace avgen::app
