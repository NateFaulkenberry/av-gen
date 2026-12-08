#pragma once

// Milestone 0.1 control interface (ADR-007): transport, response gains, generated parameter
// panel, analysis debug plots, and performance readout. Reads and writes the engine only
// through its public API and the parameter system.
//
// Since the editor shell (ADR-076) this also owns the workspace around the world: the menu bar,
// the dockspace the world shows through, the status bar, and which panels are open. The panels
// themselves are unchanged -- they are docked instead of floating, and nothing else about them
// moved.

#include <array>
#include "app/camera_director.hpp"
#include "app/engine.hpp"
#include "audio/audio_input.hpp"
#include "control/midi.hpp"
#include "app/examples.hpp"
#include "labs/lab.hpp"
#include "app/render_job.hpp"
#include "app/output_manager.hpp"
#include "app/projection.hpp"
#include "app/render_settings.hpp"
#include "app/frame_range.hpp"
#include "pathtrace/trace_job.hpp"
#include "rendering/scene_renderer.hpp"
#include "rendering/sdf_renderer.hpp"
#include "ui/frame_graph.hpp"
#include "ui/load_indicator.hpp"
#include "ui/composition_panel.hpp"
#include "ui/director_panel.hpp"
#include "ui/sequence_panel.hpp"
#include "ui/midi_panel.hpp"
#include "ui/settings_panel.hpp"
#include "ui/transport_bar.hpp"
#include "ui/editor_layout.hpp"
#include "ui/output_preview.hpp"
#include "ui/theme.hpp"
#include "ui/route_row_logic.hpp"
#include "ui/ui_logic.hpp"
#include "ui/shell/commands.hpp"

#include <algorithm>
#include "ui/graph_editor.hpp"
#include "ui/help_panel.hpp"
#include "ui/world_builder_panel.hpp"
#include "ui/world_edit_panel.hpp"
#include "app/edit_capture.hpp"
#include "app/edit_system.hpp"
#include "ui/world_editor.hpp"
#include "ui/world_panel.hpp"

#include <filesystem>
#include <functional>
#include <future>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace avgen::ui {

struct FrameStats {
    double fps = 0.0;
    double cpuFrameMs = 0.0;      // work only (excludes vsync wait)
    double frameIntervalMs = 0.0; // wall time between frames
    double gpuFrameMs = -1.0;
    std::uint32_t drawCalls = 0;
    std::uint32_t triangles = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    // §15-§17. The extent the *scene* pass shaded, which after the adaptive render scale is no
    // longer derivable from the canvas size above it. Reported separately rather than instead,
    // because "the canvas is 3.98 Mpx and the world was drawn at 1.0" is the whole statement and
    // either half alone is misleading.
    std::uint32_t sceneWidth = 0;
    std::uint32_t sceneHeight = 0;
    std::string adapter;
    std::string backend;
    rendering::ProceduralStats procedural;
    rendering::SimulationStats simulation; // ADR-1119/1120: grids, agents, checkpoints
    rendering::FieldAudioStats fieldAudio; // ADR-1116: the audio ring
    rendering::SdfStats sdf;
    rendering::ParticleStats particles;
};

class ControlPanel {
public:
    // ADR-2364: the panels' selection is the Studio store's; the store outlives the panel.
    explicit ControlPanel(studio::StudioStore& store) : world(store), editor(store.workspace.project.selection) {}

    // Called when the user asks to open a file. The host shows the dialog and loads the file.
    // Cuts the camera to the loaded track (ADR-075). A callback rather than something this panel
    // does itself, because directing mutates the engine's timeline and the panel does not own it.
    std::function<void()> onDirectCamera;
    // Hands the camera back to the viewport, parking the director's cut rather than clearing it
    // (ADR-582).
    std::function<void()> onClearCameraAutomation;
    // ADR-582: puts a parked cut back exactly as it was, and throws a cut away on purpose. The
    // second is the only camera action that deletes anything, so the panel asks first.
    std::function<void()> onResumeDirector;
    std::function<void()> onDiscardDirectorsCut;
    // The Auto-director's settings (section 9). Held here rather than inside the panel so the host
    // owns them and a re-cut uses what the user last chose; the panel edits them in place and calls
    // `onDirectCamera` when one changes while the camera is already directed.
    app::AutoDirectorSettings* autoDirector = nullptr;
    // What the last cut actually does, set by the host after each direct (ADR-203). A cap is a
    // request the geometry can refuse -- the camera still has to cross the ground between subjects
    // in the time the music gave the shot -- and a slider whose limit is invisible reads as a
    // slider that does not work, which is how this one was reported.
    std::string directorSummary;
    // The application's edit system (ADR-101). The menu is a consumer of it, never an owner: an
    // item asks `canExecute` to decide whether to grey itself and calls `execute` to act, so the
    // menu and the keyboard cannot come to disagree about what is available or what it does.
    app::EditSystem* edits = nullptr;
    // Take the camera back for the viewport. Through the host because it is more than a flag: a
    // directed *main* camera also carries timeline tracks that would overwrite the next drag, and
    // `Application::ensureFreeCamera` is the one place that knows both halves.
    //
    // ADR-391 left this **deliberate hand-back only**. Navigating no longer needs it -- the editor
    // viewpoint is not the film's camera -- so the only caller left is somebody saying, in words,
    // "give me the film's camera". Since ADR-582 that parks the cut rather than discarding it.
    std::function<void()> onFreeCamera;
    // ---- what the viewport is looking through (ADR-391) ----------------------------------------
    //
    // The user's choice, published by the host each frame, and the way back. The panel does not own
    // it: the rule that narrows it (an output frame preview, an open output) is the host's, and a
    // panel that kept its own copy would be a second answer to "what is on screen".
    scene::ViewportView viewportView;
    // True when the choice above is being overruled and the canvas is showing the film whatever the
    // user picked, with `viewportViewNote` saying why. The control has to explain itself rather than
    // silently disagree with its own state -- a toggle that reads "editor" over a frame that is the
    // film's is the defect this whole change is about.
    bool viewportViewForced = false;
    std::string viewportViewNote;
    std::function<void(scene::ViewportView)> onViewportView;
    // Move the viewport to a pose, through the host's one seam (`Application::setViewportPose`), so
    // "go to camera" lands wherever navigation lands and cannot become a second way to write the
    // film's camera by accident.
    std::function<void(glm::vec3 /*eye*/, glm::vec3 /*target*/)> onMoveViewport;
    // The camera lock (viewport brief §7). Read and written by the Cameras panel; owned by the
    // application, because what it guards is the application's `releaseDirectedCamera`.
    bool* cameraLocked = nullptr;
    // Whether this project's camera is baked at all -- there is nothing to lock when it is not.
    bool cameraDirected = false;
    std::function<void()> onOpenAudio;
    std::function<void()> onOpenScene;
    std::function<void()> onOpenEnvironment;
    std::function<void()> onOrbScene;
    std::function<void()> onOpenProject;
    std::function<void()> onOpenShader;
    std::function<void()> onSaveScene;
    std::function<void()> onAddGltfNode;
    std::function<void()> onAddSceneNode;
    std::function<void()> onOpenPostShader;
    // Compile error lookup for a shader layer id (from the GPU side); may be empty.
    std::function<std::string(std::uint32_t)> shaderErrorFor;
    std::function<void()> onSaveProject;      // Save As
    std::function<void()> onSaveProjectHere;  // Save to the current project path
    std::function<void()> onNewProject;
    std::function<void()> onExportBundle;
    std::function<void(const std::filesystem::path&)> onOpenRecent;
    std::vector<std::filesystem::path> recentProjects; // shown in File > Open Recent
    std::vector<app::ExampleInfo> examples;             // File > Examples > Live and Offline
    std::function<void(const app::ExampleInfo&)> onOpenExample;
    // File > Engineering Labs (ADR-261). The host opens the lab's fixture and applies its overlay
    // profile; the menu itself holds no lab knowledge beyond the registry it prints.
    std::function<void(const labs::LabDescriptor&)> onOpenLab;
    // Offline rendering (1.0): the host owns the settings, the job and the queue.
    app::RenderSettings* renderSettings = nullptr;
    // ADR-186 lifts the distance limits for a render and not for the viewport, which leaves the
    // editor showing a herd that stutters and freezes while the deliverable shows one that does
    // not. Verified rather than assumed: a wide shot at 420 m renders `coarse 0, skipped 0` where
    // the same shot with the limits kept reports `skipped 21`. This lets the viewport be put on
    // the render's terms so a wide shot can be judged against what will actually ship.
    bool* liftViewportLimits = nullptr;
    std::function<void()> onStartRender;
    std::function<void()> onCancelRender;

    // ---- path tracing (ADR-351, spec section 67) -------------------------------------------------
    //
    // A choice WITHIN this panel, not a second panel beside it: the renderer is a radio at the top
    // and everything below it -- resolution, output path, the Render button, the progress line --
    // is the same affordance serving whichever renderer is selected.
    //
    // The panel holds NO trace state of its own. `pathTraceSettings` points at settings the
    // Application owns, exactly as `renderSettings` does, and `pathTraceProgress` reads the job.
    // Anything the job does not own does not live here: two sources of truth for a render's state
    // is how a UI ends up showing "rendering" after a job has failed.
    //
    // One struct rather than the five loose pointers this used to be (ADR-366). They were five
    // because nothing persisted them and each had grown where it was needed; now they are the
    // project's own `pathtrace` block and the panel edits it the way it edits `render`.
    app::PathTraceSettings* pathTraceSettings = nullptr;
    bool pathTraceDenoiseAvailable = false;   // false greys the checkbox and explains why
    std::function<pathtrace::TraceProgress()> pathTraceProgress;
    // ADR-383: a path-traced SEQUENCE reports frames as well as samples, so it has its own reader
    // rather than being squeezed into a single frame's progress. Empty optional means there is no
    // sequence -- which is not the same as a sequence with no frames done.
    std::function<std::optional<app::SequenceProgress>()> pathTraceSequenceProgress;
    std::function<std::pair<std::uint32_t, std::uint32_t>()> pathTraceSequenceSamples;
    std::function<void()> onStartPathTrace;
    std::function<void()> onCancelPathTrace;
    std::function<void()> onChoosePathTraceOutput;
    std::function<void()> onEnqueueRender;
    std::function<void()> onRunQueue;
    std::function<void()> onChooseRenderOutput;
    std::function<void(const std::string&)> onUseAudioInput; // "" = default device
    std::function<void()> onStopAudioInput;
    // ADR-1025: the Live panel. Audio input by name ("" = none), MIDI source filter ("*" = every source), smoothing.
    std::function<void(const std::string&)> onLiveAudioInput;
    // ADR-1521: the Live panel's channel map for the open input.
    std::function<void(std::vector<audio::InputSource>)> onLiveInputSources;
    std::function<void(std::vector<std::uint32_t>)> onLiveInputMain; // the main mix's channels; empty = all
    std::function<void(const std::string&)> onLiveMidiInput;
    std::function<void(float)> onLiveSmoothing;
    // ADR-1063/1341: the live scene switcher. The names the Scene dropdown lists (every live example), each one's
    // family (shown as a heading above its run of scenes), which of them is open (-1 none), and the request to open
    // one (by index into the list).
    std::vector<std::string> liveScenes;
    std::vector<std::string> liveSceneFamilies;
    int liveSceneCurrent = -1;
    std::function<void(int)> onLiveScene;
    // ADR-1026: the Live panel's projection. The host owns the state machine and the output; the panel shows what
    // the host says and asks. The display, fullscreen, size and scaling choices are written straight into
    // `settings.settings->projection` and announced with onProjectionSettingsChanged (saved, and a running
    // projection reopens with them).
    struct ProjectionView {
        bool active = false;      // the button says Stop
        std::string status;       // where it is projecting, or why it stopped
    } projection;
    std::function<void()> onStartProjection;
    std::function<void()> onStopProjection;
    std::function<void()> onProjectionSettingsChanged;
    // ADR-1087: the live quality, as the host applied it this frame. The Quality and Target choices
    // are written straight into `settings.settings` (liveQualityPinned, liveTargetFps) and announced
    // with onLiveQualityChanged (saved); the host picks them up on its next frame.
    struct LiveQualityView {
        bool available = false;    // the live editor has applied a rung
        bool automatic = true;     // the ladder is free to move; false = pinned at `level`
        std::string level;         // "Ultra" .. "Emergency"
        double targetFps = 60.0;
        double targetFrameMs = 16.67;
        double budgetMs = 14.67;   // the GPU budget the target implies
        double gpuMs = -1.0;       // smoothed; -1 = no timing yet
        double cpuMs = -1.0;       // the main thread's work, smoothed
        bool cpuOverFrame = false; // latched (hysteresis): the CPU alone is longer than a frame at the target
        bool atBottomOver = false; // latched: automatic, at the bottom, and the GPU still over the budget
        float renderScale = 1.0f;
        std::uint32_t internalWidth = 0, internalHeight = 0;
        std::uint32_t outputWidth = 0, outputHeight = 0;
        std::string strategy;      // "resolution first", ...
        bool strategyStated = false; // the project says so (live.qualityStrategy); else the default
        std::uint64_t transitions = 0;
        std::uint64_t heldByCpu = 0;
        bool atBottom = false;     // automatic and at Emergency: nothing left to give
        bool qualityFromCommandLine = false; // --live-quality / --adaptive-scale outrank the setting
        bool targetFromCommandLine = false;  // --live-target
        // ADR-1099..1105
        std::string profile = "QUALITY";   // the profile in force
        bool profileStated = false;        // the project chose it (live.profile)
        std::string minimumLevel;          // the lowest level the project allows
        bool unsustainable = false;        // at the minimum and still over the budget (paced: still missing frames)
        bool paced = false;                // ADR-1362: the loop is capped at the target; misses decide, not the GPU
        int recentMisses = 0;              // ADR-1362: deadline misses in the level's recent frames (paced only)
        // ADR-1600: why Auto last dropped a level (the misses that decided it, the pass that grew), "" = never
        std::string lastDrop;
        std::uint64_t drops = 0;
        std::string priority;              // the project's degradation order, "" = the strategy's table
        std::uint64_t reverts = 0;         // raises undone by the recovery rule
        std::string overrides;             // the project's Optimize ceilings as JSON, "" = none
        rendering::QualitySettings quality; // every lever as the frame uses it
    } liveQuality;
    std::function<void()> onLiveQualityChanged;
    // ---- ADR-1100..1102: the Live Performance section of the Performance panel, and the Live panel's choices ----
    // Filled by the host about twice a second from the frames it rendered (rolling medians), never by the panel.
    struct PerformanceInsight {
        bool available = false;
        double targetFps = 60.0;
        double budgetMs = 16.67;        // the frame budget (1000 / target)
        double medianFrameMs = -1.0;    // over the last ~2 s
        double medianGpuMs = -1.0;      // the span, capped by the interval (ADR-1085)
        double medianCpuMs = -1.0;
        std::vector<std::pair<std::string, double>> gpuCategories; // rolling medians, the profiler's categories
        // The resource inspector: a heading, then its lines, in plain words.
        std::vector<std::pair<std::string, std::vector<std::string>>> resources;
    } perfInsight;
    // The Optimize review's rows, from the host (the live profiler's rules over the rolling medians). Estimated only.
    struct OptimizeCandidateView {
        std::string id, title, suggestion, lever, risk, basis;
        double costMs = 0.0, lowMs = 0.0, highMs = 0.0;
        bool applicable = false; // has a form the project can keep (a ceiling); a diagnostic arm does not
    };
    std::function<std::vector<OptimizeCandidateView>()> onOptimizeReview;
    // Writes the chosen levers into the project's live.overrides through the operator's Session: one entry of the
    // one history (ADR-2415), undone with Edit > Undo.
    std::function<void(const std::vector<std::string>& levers)> onApplyOptimization;
    std::string optimizationStatus;
    // The Live panel's project choices (live.profile, live.minimumLevel) and Save live profile (ADR-1100).
    std::function<void(int profile)> onSetLiveProfile;   // -1 = unset, else QualityProfile
    std::function<void(int minimum)> onSetLiveMinimum;   // -1 = unset, else LiveQualityLevel
    std::function<void()> onSaveLiveProfile;
    std::function<void()> onMeasureMemory;
    std::string memoryReport;
    // Outputs (1.2): the host owns the OutputManager; the tab edits descriptors and asks to reopen.
    app::OutputManager* outputs = nullptr;
    std::function<void()> onOutputsChanged; // re-open windows after add/remove/edit
    std::string shareStatus;                // describe() + live stats from the host
    // ADR-2426 (F-8): the Live panel's sections one by one, drawn in place by Show setup. `drawLive` is these in order.
    // Show setup draws the sections in a readable column: normal-size buttons and no repeated heading. Advanced's Live
    // panel leaves it false and is unchanged.
    bool liveCompact = false;
    void refreshLiveDevices();
    void drawLiveProjection(app::Engine& engine);
    void drawLiveQuality(app::Engine& engine);
    void drawLiveAudio(app::Engine& engine);
    void drawLiveMidi(app::Engine& engine);
    void drawLiveFeel(app::Engine& engine);
    void drawLiveOsc(app::Engine& engine);       // the OSC receiver: on, port, what it is listening on
    void drawOutputs(app::Engine& engine) { drawOutputsTab(engine); } // output windows and the Syphon / NDI share
    std::function<void(const std::string&, const std::string&)> onShare; // kind ("syphon"/"ndi"/"off"), name
    std::function<app::RenderProgress()> renderProgress; // empty when no job is running
    // ADR-364: the viewport's state during a render, and the evidence that it is real. A
    // suspension that is switched on and has skipped zero frames is not happening, and the count
    // is in the panel so a person can see that rather than having to trust it.
    bool viewportSuspended = false;
    std::uint64_t viewportFramesSuspended = 0;

    // ---- watching the deliverable's own frames (ADR-320) ---------------------------------------
    //
    // Not a second render of the same moment: these are the pixels `RenderJob` hashed and handed to
    // the encoder, downscaled and uploaded by the host into one fixed 512x512 texture that is
    // created once and written into in place -- recreating it per frame would make ImGui cache a
    // new bind group per frame, and the only way to clear that cache in this backend is to
    // invalidate the whole device object set.
    struct RenderFramePreview {
        bool enabled = false;            // the toggle; persisted in AppSettings (ADR-225)
        std::uint64_t texture = 0;       // ImTextureID of the host's upload target; 0 = nothing yet
        float u1 = 0.0f;                 // the corner of it the frame occupies
        float v1 = 0.0f;
        std::uint32_t width = 0;         // the copy's size
        std::uint32_t height = 0;
        std::uint32_t sourceWidth = 0;   // the deliverable's size it was sampled from
        std::uint32_t sourceHeight = 0;
        std::uint64_t index = 0;         // which frame of the sequence this is
        std::uint64_t hash = 0;          // that frame's own hash, as written to the file
        bool linearSource = false;       // an EXR render: the panel must say the tone map is not applied
        bool live = false;               // a render is running; false = the last frame of one that ended
        std::uint64_t dropped = 0;       // frames the UI was too slow to collect (the drop policy working)
        [[nodiscard]] bool hasFrame() const { return texture != 0 && width > 0 && height > 0; }
    };
    RenderFramePreview renderPreview;
    std::size_t queuedRenders = 0;
    std::string videoBackends; // describeVideoBackends()

    // The frame to show in the canvas, as the ImGui texture id for the render target the host just
    // drew into (a WGPUTextureView, in this backend). Zero before the first frame exists.
    std::uint64_t canvasTexture = 0;
    // ADR-233: the sky on screen is behind the sky the parameters ask for, because a lighting drag
    // is still moving and the IBL rebuild is waiting for it to stop. The host sets it per frame
    // from the renderer. A picture that is deliberately stale has to say so -- the same rule that
    // put `proceduralsAwaitingRebuild()` on the canvas.
    bool environmentBehind = false;
    rendering::SceneRenderer* renderer = nullptr; // selected-object diagnostics, developer-only
    // §13: a rolling window of recent frames, so the dashboard shows a distribution rather than
    // whatever this frame happened to be. A single sample of a frame time says very little on this
    // machine -- the same scene reads 10.9 ms and 13.7 ms in consecutive runs.
    static constexpr std::size_t kPerfHistory = 180;
    // ADR-1100: the Live Performance graph's own history, by time (up to 30 s at any frame rate).
    FrameRing perfRing_; // ui/frame_graph.hpp: the history and its classification, shared with Perform's monitor
    int perfGraphSeries_ = 0; // 0 frame, 1 gpu, 2 cpu
    float perfGraphSeconds_ = 10.0f;
    bool optimizeOpen_ = false;
    std::vector<OptimizeCandidateView> optimizeRows_;
    std::vector<char> optimizeTicks_;
    void drawLivePerformance(const FrameStats& stats);
    void drawOptimizeReview();
    std::array<float, kPerfHistory> frameMsHistory_{};
    std::array<float, kPerfHistory> gpuMsHistory_{};
    std::size_t perfCursor_ = 0;
    std::uint64_t perfSamples_ = 0;

    // ADR-2294: the Advanced workspace's body -- the canvas and every legacy panel, unchanged -- docked into the
    // shell's `dockspace` for it. The menu bar and the status bar are the shell's.
    void drawAdvanced(app::Engine& engine, const FrameStats& stats, ImGuiID dockspace, bool rebuildLayout);
    // ADR-2365: the Inspect workspace's viewport. The same picture, picking and camera as Advanced's canvas, in its own
    // window ("Viewport###inspect.canvas") docked at `node`; the world editor runs read-only there (no gizmo, no
    // placement) and draws the selection's outlines; `overlay` draws Inspect's toolbar and "Where in frame?" over the
    // image rectangle and returns true while the pointer is on that chrome (the canvas is then not hovered, so a click
    // on a toolbar button is not also a pick).
    // ADR-2410: the Edit workspace draws the same canvas in its own window ("Viewport###edit.canvas"); the world editor
    // is writable there (the gizmo, placement) when the application has not made it read-only.
    void drawInspectCanvas(app::Engine& engine, ImGuiID node, const std::function<bool(const CanvasRect&)>& overlay,
                           const char* windowName = "Viewport###inspect.canvas");
    // Binds this panel's menu items, declared in ui/shell/command_table.cpp, to what they do and when they can.
    void contributeCommands(shell::CommandRegistry& registry, app::Engine& engine);
    // The File menu's lists (Open Recent, Examples, Engineering Labs), drawn by the shell inside File.
    void drawMenuExtension(std::string_view menu, int section);
    // Shows a legacy panel by its window id ("Render") and the Advanced workspace it lives in (a status item's click).
    void revealPanel(std::string_view panelId);
    // Opens the Help panel on a topic (and the Advanced workspace, where it lives).
    void openHelpTopic(const std::string& topic);
    // Set by the host: show the Advanced workspace (a legacy panel or the Help panel was asked for).
    std::function<void()> onRevealAdvanced;
    // C1, the one-writer guard: set each frame by the host while an agent task holds the writer. The panels that edit
    // the project are drawn disabled (a visual state on top of the real gate in the edit system and the Session
    // client), and the transport, the performance and analysis views, Help, Settings and the assistant panels stay
    // live. The viewport editor goes read-only through `editor.readOnly`, which the host sets with this.
    bool writeLocked = false;

    // Where the canvas ended up this frame. The host sizes the next frame's render target, the
    // camera's aspect and every click's coordinates from this, so it is the shell's one output.
    [[nodiscard]] const CanvasRect& canvas() const { return canvas_; }

    // ---- the output preview (ADR-246, output-preview spec) -------------------------------------
    //
    // The editor-local half. The project-owned half -- the output's width, height and frame rate --
    // is `renderSettings` above and is deliberately not restated here: one output configuration,
    // which is the whole of the spec's §5.1.
    //
    // Public because the host owns the persistence (it goes into `AppSettings`, ADR-225) and
    // because the host has to read it to size the frame's render target. The panel edits it in
    // place, exactly as it does `canvasRenderScale`.
    PreviewViewState preview;
    // What the host should resize the renderer and the engine's viewport to this frame, and why.
    // Computed by the panel from `preview`, the canvas it was just laid out at, and the project's
    // output size -- one place, so the extent the picture is rendered at and the rectangle it is
    // drawn into cannot come to disagree. Zero width before the first frame is laid out.
    [[nodiscard]] const PreviewRender& previewRender() const { return previewRender_; }
    // Where the frame ended up this frame, in window points. The canvas when the mode is Workspace.
    [[nodiscard]] const PreviewFrame& previewFrame() const { return previewFrame_; }
    // The adapter's per-axis texture limit, for validating a custom output resolution against the
    // machine rather than against a constant (spec §5.3). The host sets it from
    // `gpu::Capabilities::limits`; zero keeps `ui::kMaxOutputDimension`.
    std::uint32_t maxTextureDimension = 0;
    // Set by the host while the output's resolution is being rebuilt on the GPU, so the toolbar can
    // say the preview is busy rather than appearing to have ignored the change (spec §15).
    bool previewResizing = false;
    // Entering fullscreen preview closes every panel and leaves the canvas the whole window;
    // leaving it puts back exactly what was open. Held here rather than in `EditorLayout` because
    // it is a *suspended* state and not a layout: it must not be written to the layout file, or a
    // crash in fullscreen would reopen the editor with no panels at all.
    void setFullscreenPreview(bool on);
    // What the camera indicator says (spec §8.1). Set by the host each frame from the engine, and
    // deliberately a string rather than a camera handle: this editor has exactly one camera --
    // `scene::Scene::camera` -- and the only thing there is to report is *what is driving it*
    // (the timeline's baked shot keys, the free viewport gesture, or the orbit). See ADR-246 for
    // why this is the single seam a camera-selection system would arrive at.
    std::string previewCameraLabel = "camera";

    // Where the open-panel set is kept, and whether ImGui found a dock tree of its own. Without a
    // dock tree the shell has to build the default one before the first panel is submitted, or
    // every panel spends its first frame floating in the middle of the world.
    void setLayoutStore(std::filesystem::path file, bool imguiHasSavedLayout);
    // Writes the open-panel set now, whether or not the throttle is due. The host calls this on
    // the way out; ImGui saves its own ini from DestroyContext.
    void saveLayout();
    // Default panels open, default dock tree rebuilt on the next frame.
    void restoreDefaultLayout();

    // World authoring (ADR-031): layers, overview, inspector, states, macros, debug options.
    // The host reads `world.debug` to build the debug-draw geometry each frame.
    WorldPanel world;
    // ADR-066: the recipe, Generate World, and the job monitor. Given the job system
    // and builder by the host so the panel owns no scheduling of its own.
    WorldBuilderPanel worldBuilder;
    // ADR-092: the world editor -- modes, the ghost, selection, gizmos and undo -- and the one
    // panel that shows its controls. The editor is public because the host has to ask it whether
    // the mouse belongs to it before starting a camera gesture, and has to hand it what the GPU
    // picker resolved a click to.
    WorldEditor editor;
    WorldEditPanel editPanel;
    app::JobSystem* jobs = nullptr;
    app::WorldBuilder* builder = nullptr;
    // Procedural graph editor (ADR-028); the host re-installs the graph when it changes.
    GraphEditor graphEditor;
    // The 2D composition over the frame (ADR-083): the layer stack and its inspector.
    CompositionPanel composition;
    SequencePanel sequence;
    // The application's transport (ADR-102): drawn full across the top of the Sequence panel and
    // compact in Control. One instance, so the time format chosen in one place is the one the other
    // shows.
    TransportBar transport;
    // The documentation (help-system spec). Owns its own content database and loads it lazily on
    // the first frame it is drawn, so a session that never opens Help pays nothing for it.
    HelpPanel help;
    // The AI control plane's Director panel (ADR-094). Inert until the host installs a control plane, which is what
    // makes AI optional rather than load-bearing. (ADR-2398 retired the AI Assistant panel: Create is the assistant.)
    DirectorPanel director; // spec §35: the AI's proposal as a plan (ADR-762)
    SettingsPanel settings; // drawn by the shell's Settings window (ADR-2398 retired the docked copy)
    MidiPanel midi; // ADR-1704

    // How much of the canvas's pixel count the world is actually rendered at, before being shown
    // stretched to fill it (ADR-084). One means every canvas pixel, which is what the editor has
    // always done and remains the default.
    //
    // Worth a control because of what the canvas actually is. The editor renders the world at the
    // canvas's size times the display's backing scale, and on this machine that is 2880x1166 --
    // 3.36 Mpx, against the 1.30 Mpx of the "1440x900" the renderer benchmarks quote. The world is
    // 2.6x the size everyone thinks it is, and at 0.75 or 0.5 it is 1.9 Mpx or 0.84 Mpx, which is
    // the difference between an editor whose frame is the GPU's and one whose frame is the
    // display's. Sharpness for responsiveness is a trade the person doing the work should get to
    // make, and it belongs to the editor rather than the renderer: nothing about the picture
    // changes, only how many pixels of it are computed before it is shown.
    float canvasRenderScale = 1.0f;
    // ADR-2363: --canvas-size. When set, the canvas shows the picture letterboxed at this pixel size (and the host
    // renders exactly that many pixels), unless the output frame is showing, which places it itself.
    std::optional<std::pair<std::uint32_t, std::uint32_t>> pinnedCanvas;

    [[nodiscard]] const EditorLayout& layout() const { return layout_; }
    // Writable for the host: the scripted-interaction driver (app/ui_script.hpp) toggles
    // panels through the same flags the View menu writes, so a benchmark opens and closes a
    // panel exactly as a person does rather than through a side door of its own.
    [[nodiscard]] EditorLayout& layout() { return layout_; }
    [[nodiscard]] const std::string& statusMessage() const { return status_; }
    // A status message stays on screen until something replaces it, and before this it stayed
    // *forever*: "opened night-shift.json" was still in the bar an hour later, beside a frame rate
    // that had moved on, which is how a status bar stops being read at all.
    //
    // It is not cleared on a timer either, because some of these are errors and an error a person
    // was not looking at when it arrived must not vanish. It ages instead: full strength while it
    // is news, then muted, so the bar can be scanned for *fresh* information without anything ever
    // being taken away.
    void setStatus(std::string message) {
        status_ = std::move(message);
        statusAgeSeconds_ = 0.0;
    }

    // ---- what the world is doing (the brief's sections 4 and 5) ----------------------------------
    //
    // Two different things, deliberately kept apart because they behave differently and one of them
    // cannot do what the other can.
    //
    // **Processing** is work that happens *across* frames while the editor keeps running: a
    // procedural object holding its regeneration back until a slider stops moving (ADR-084), a
    // world-generation job on the job system, a song being analyzed. The canvas can show this
    // properly -- it fades in after a threshold, it animates, and the scene underneath stays live
    // and interactive. This is the case the brief's section 4 describes and the one where an
    // indicator is worth having.
    //
    // **Loading** is a single synchronous call that owns the main thread until it returns. The
    // editor is not running during it and no indicator drawn from inside it could be seen, because
    // nothing presents a frame. What the editor can honestly do is say so *before* it begins: the
    // host defers an open by one frame, paints "Opening <name>" over the canvas, and does the work
    // on the frame after. The window then holds that picture for the length of the load instead of
    // a stale editor that looks like it ignored the click.
    //
    // Which is worth stating plainly rather than dressing up: the freeze is the same length. What
    // changed is that it stops being a mystery -- and separately, `world::scatter` being threaded
    // made it about a third shorter, which is the part that is actually a fix.
    // The state, its owner and the rule that clears it are in ui/load_indicator.hpp (ADR-2297).
    LoadIndicator loading;

private:
    void drawTransport(app::Engine& engine);
    void drawResponse(app::Engine& engine);
    void drawParameters(app::Engine& engine);
    void drawAnalysis(app::Engine& engine);
    void drawSonic(app::Engine& engine); // ADR-1020: the Sonic Garden diagnostic view
    void drawLive(app::Engine& engine);  // ADR-1025: live Sonic input (devices, status, enable, AA, feel)
    void drawPerformance(app::Engine& engine, const FrameStats& stats);
    // §13. The dashboard: where the frame's time goes, what it contains, and the arms that take a
    // subsystem away. Separate from `drawPerformance`, which is Control's compact summary line.
    void drawPerformanceDashboard(app::Engine& engine, const FrameStats& stats);
    // The forensic isolation arms, drawn in both Control and Performance. One function, so the two
    // surfaces cannot come to offer different arms -- which is how an inert checkbox appears.
    void drawForensicArms();
    void drawModulation(app::Engine& engine);
    void drawRoutesTab(app::Engine& engine);
    void drawSourcesTab(app::Engine& engine);
    void drawPresetsTab(app::Engine& engine);
    void drawShadersTab(app::Engine& engine);
    void drawSceneTab(app::Engine& engine);
    void drawTimelineTab(app::Engine& engine);
    void drawRender(app::Engine& engine);
    // The path-tracing half of the Render panel. Split out only for length; it shares the
    // panel's resolution control, its output path and its Separator rhythm.
    void drawPathTrace();
    void drawViewportSuspension();
    // Which renderer the Render panel is currently showing. Not a render setting -- it is
    // which set of controls is on screen -- so it lives with the panel and nowhere else.
    int rendererChoice_ = 0;   // 0 = realtime, 1 = path trace
    void drawAutoDirector(app::Engine& engine);
    // ADR-249: Song Mode's half of that panel. Separate because it is a different question --
    // how faithfully to execute an authored song -- and because the other half is long enough.
    void drawSongDirector(app::Engine& engine, app::AutoDirectorSettings& settings);
    // The camera library (ADR-245). Deliberately the smallest surface that lets a novice do the six
    // things the multi-camera brief asks for -- make a camera, put it where the viewport is looking,
    // see which one is live, give it to the Auto-director, put it on the timeline, delete it -- with
    // everything past that reachable through the ordinary Parameters and Sequence panels, because a
    // camera's channels are ordinary parameters and its shots are ordinary spans. The one exception
    // is how a follow camera moves (ADR-911), which is rig settings rather than parameters and so
    // has no other home: drawn from `scene::followControls()` under the selected camera's lens.
    void drawCameras(app::Engine& engine);
    // The selected rig's follow rows. Edits `rig` (the section's working copy), sets `changed` and
    // an undo label, and opens `rigSliderDrag_` on a slider press, exactly as the lens slider does;
    // `drawCameras` installs the result.
    void drawFollowControls(scene::CameraRig& rig, bool haveTerrain, app::Engine& engine, bool& changed,
                            std::string& editLabel);
    // The camera the library has selected, by id. Not the *active* camera, which is the engine's
    // (`Engine::activeCamera`) and is never decided here: an editor selection and a director's
    // choice are different questions and conflating them is the mistake this whole ADR is about.
    std::uint32_t selectedCamera_ = 0;

public:
    // Canvas -> panel. Before this, `selectedCamera_` was a private id with **no observer
    // anywhere**: choosing a camera here changed nothing in the viewport and nothing in the
    // viewport could choose one. The panel -> Canvas direction is `drawCameras`, which writes the
    // editor's `Selection` when a row is clicked.
    void selectCamera(std::uint32_t id) { selectedCamera_ = id; }
    [[nodiscard]] std::uint32_t selectedCamera() const { return selectedCamera_; }

private:
    std::string cameraProblem_;
    // A rig slider's drag -- the lens, or a follow setting -- measured from press to release so a
    // drag is one undo step rather than sixty (ADR-752). Open only while a slider is held.
    app::EditCapture rigSliderDrag_;
    void drawControlTab(app::Engine& engine);
    void drawOutputsTab(app::Engine& engine);
    void drawWorldWindow(app::Engine& engine);
    void drawWorldBuilderWindow(app::Engine& engine);
    void drawEditWindow(app::Engine& engine);
    // Runs the world editor and draws it over the world, inside the canvas window.
    //
    // Two rectangles, and the difference is load-bearing (ADR-246). `rect` is the canvas window and
    // decides whose the pointer is; `frame` is where the picture actually is and is what every
    // coordinate conversion divides by. They are the same rectangle in Workspace mode.
    void drawViewportEditor(app::Engine& engine, const CanvasRect& rect, const PreviewFrame& frame);
    // The preview's toolbar across the top of the canvas, and the guides over the frame. Both are
    // editor presentation inside the canvas window's own draw list: neither can reach a render.
    void drawPreviewToolbar(app::Engine& engine, const CanvasRect& rect);
    // Last frame's measured width of the floating preview toolbar, which is what bottom-centring it
    // needs and what an auto-sizing child cannot report until after it is drawn.
    float previewToolbarWidth_ = 0.0f;
    // Takes the engine because the viewport-ownership control lives here: it has to ask the
    // composition which camera is live and be able to hand the viewport back.
    void drawPreviewFrameControls(app::Engine& engine);
    void drawPreviewGuides(const PreviewFrame& frame);
    // The output resolution editor (presets + custom), shared by the toolbar and the Render panel
    // so the two cannot come to offer different sizes. Returns true when it changed the settings.
    bool drawOutputResolutionControls(app::RenderSettings& output);
    // The processing / loading indicator over the canvas. Inside the canvas window's draw list,
    // never in `ui::drawViewportOverlay` -- see the note at the definition.
    void drawCanvasActivity(app::Engine& engine, const CanvasRect& rect);
    void drawCanvasContextMenu(app::Engine& engine, const CanvasRect& rect);
    void drawGraphWindow(app::Engine& engine);
    // ---- the shell (ADR-076; the menus and the status bar moved to ui/shell in ADR-2294) ----
    void drawPanels(app::Engine& engine, const FrameStats& stats);
    // Writes the open-panel set when it has moved and the throttle is due.
    void serviceLayoutStore();

    EditorLayout layout_;
    CanvasRect canvas_;
    // ADR-246. Recomputed every frame from the canvas ImGui has just laid out; read by the host at
    // the top of the next frame, exactly as `canvas_` is.
    PreviewFrame previewFrame_;
    PreviewRender previewRender_;
    // The panel set that was open before fullscreen preview was entered, restored on the way out.
    std::vector<std::string> suspendedPanels_;
    // The last output size the toolbar refused, and why. Kept so the message stays on screen while
    // the boxes still show the rejected numbers (spec §5.3: "Preserve the last valid configuration
    // if the new value is rejected").
    std::uint32_t pendingOutputWidth_ = 0;
    std::uint32_t pendingOutputHeight_ = 0;
    std::string outputError_;
    // How long the world has been busy, for the canvas's processing indicator.
    ProcessingTracker processing_;
    // Right-click over the canvas: a menu only if the press did not travel, because a right-drag
    // there is the camera looking around. See `drawCanvasContextMenu`.
    ContextClickTracker canvasContextClick_;
    double statusAgeSeconds_ = 0.0;
    // Full strength while the message is news, then muted. Warm rather than red: most of what goes
    // through here is an outcome rather than a fault, and a bar that shouts at every load teaches
    // the same lesson an indicator with no threshold does.
    [[nodiscard]] ImVec4 statusColour() const {
        constexpr double kFresh = 6.0;
        constexpr double kFade = 2.0;
        const float t = static_cast<float>(
            std::clamp((statusAgeSeconds_ - kFresh) / kFade, 0.0, 1.0));
        const ImVec4 fresh(1.0f, 0.6f, 0.4f, 1.0f);
        const ImVec4 old = ImGui::ColorConvertU32ToFloat4(palette().textMuted);
        return ImVec4(fresh.x + (old.x - fresh.x) * t, fresh.y + (old.y - fresh.y) * t,
                      fresh.z + (old.z - fresh.z) * t, 1.0f);
    }
    std::filesystem::path layoutFile_;
    std::uint64_t storedLayoutSignature_ = 0;
    double lastLayoutSave_ = 0.0;
    bool rebuildLayout_ = false;
    bool firstFrame_ = true;
    int newRouteSource_ = 0;
    int newRouteTarget_ = 0;
    // ADR-902: each route row's liveness badge, re-checked when that route changed and about once a second
    // besides (a rule also reads the scene), a slice of rows per frame (ADR-1802).
    struct RouteLivenessRow {
        std::uint64_t signature = 0;
        RouteBadge badge;
    };
    std::vector<RouteLivenessRow> routeLiveness_;
    params::liveness::Registry::SetFindings routeLivenessSet_; // ADR-1802: the set rules' findings, per route
    LivenessSweep routeLivenessSweep_;                         // ADR-1802: which rows the periodic refresh visits next
    std::vector<float> routeRowHeights_; // ADR-1802: each route row's height when last drawn (0 = not yet)
    int newSourceKind_ = 0;
    char newSourceName_[64] = "wobble";
    char presetName_[64] = "preset";
    char nodeName_[64] = "node";
    int newNodeKind_ = 1;
    int keyTarget_ = 0;
    int keyInterp_ = 1;
    int keyBase_ = 0;
    int cuePreset_ = 0;
    float cueMorph_ = 0.5f;
    char cueName_[64] = "cue";
    char learnSignal_[64] = "fader1";
    int learnTarget_ = 0;
    bool learnAsEvent_ = false;
    int inputDevice_ = 0;
    // ADR-1025: the Live panel's device lists, rescanned every few seconds.
    std::vector<audio::AudioDeviceInfo> liveAudioDevices_;
    // ADR-1980: the audio rescan runs off the frame (it initialises a CoreAudio context: 3-9 ms on the UI thread every
    // 3 s), and the list is swapped in when it lands. MIDI and displays stay on the frame (both under 0.1 ms).
    std::future<std::vector<audio::AudioDeviceInfo>> liveAudioScan_;
    // ADR-1521: the Inputs table's label being typed, per device channel.
    std::vector<std::array<char, 48>> liveInputLabels_;
    void drawLiveInputs(app::Engine& engine);
    std::vector<control::MidiDeviceInfo> liveMidiDevices_;
    double liveLastScan_ = -1e9;
    std::vector<app::ProjectionDisplay> liveDisplays_; // ADR-1026, rescanned with the devices
    int newOutputDisplay_ = 0;
    bool newOutputFullscreen_ = true;
    char shareName_[64] = "avgen";
    int shareKind_ = 0;
    int morphA_ = 0;
    int morphB_ = 0;
    float morphT_ = 0.0f;
    std::string status_;
    std::vector<float> plotX_;
    std::vector<float> plotY_;
    std::vector<float> waveform_;
    std::vector<float> bandHistory_[5];
    std::size_t bandHistoryHead_ = 0;
    float onsetFlash_ = 0.0f;
};

} // namespace avgen::ui
