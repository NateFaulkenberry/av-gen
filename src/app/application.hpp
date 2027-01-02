#pragma once

#include "app/cleanup_host.hpp"
#include "app/profile_pause.hpp"
#include "gpu/pipeline_compile.hpp"

// Application lifecycle: window + GPU + engine + UI in live mode, or a headless deterministic
// frame loop in offline mode (ADR-012). Both modes drive the same Engine and SceneRenderer.

#include "app/ai_edit_sink.hpp"
#include "app/autosaver.hpp"
#include "app/edit_system.hpp"
#include "app/camera_director.hpp"
#include "app/contact_sound.hpp"
#include "app/engine.hpp"
#include "platform/power.hpp"
#include "platform/vsync_clock.hpp"
#include "app/interactive_resolution.hpp"
#include "app/picture_evenness.hpp"
#include "app/present_limit.hpp"
#include "platform/present_times.hpp"
#include "app/live_drop_reason.hpp"
#include "app/viewport_camera.hpp"
#include "app/live_profile.hpp"
#include "gpu/live_frame_check.hpp"
#include "gpu/readback.hpp"
#include "scene/camera_rig.hpp"
#include "app/placement.hpp"
#include "app/viewport_pick.hpp"
#include "app/job_system.hpp"
#include "app/world_builder.hpp"
#include "app/recent_files.hpp"
#include "ui/studio/home_files.hpp"
#include "app/render_job.hpp"
#include "app/offline_render.hpp"
#include "api/engine_host.hpp"
#include "app/render_source.hpp"
#include "app/output_manager.hpp"
#include "ui/studio/perform_target.hpp"
#include "app/examples.hpp"
#include "app/live_scenes.hpp"
#include "app/set_list.hpp"
#include "app/project_switch.hpp"
#include "app/project_prepare.hpp"
#include "app/project_export.hpp"
#include "app/projection.hpp"
#include "app/render_settings.hpp"
#include "app/render_state.hpp"
#include "app/settings.hpp"
#include "app/show_opening.hpp"
#include "app/updates/updates.hpp"
#include "labs/case.hpp"
#include "labs/lab.hpp"
#include "ai/control_plane.hpp"
#include "rendering/opening_mix.hpp"
#include "rendering/composition_renderer.hpp"
#include "app/ui_script.hpp"
#include "core/frame_laps.hpp"
#include "core/phase_profiler.hpp"
#include "rendering/debug_visualizer.hpp"
#include "rendering/output_mapper.hpp"
#include "rendering/transform_history.hpp"
#include "ui/editor_layout.hpp"
#include "ui/output_preview.hpp"
#include "ui/unsaved_changes.hpp"
#include "ui/edit/gizmo_session.hpp"
#include "ui/edit/handoff_logic.hpp"
#include "ui/session/api_level.hpp"
#include "ui/session/info_poller.hpp"
#include "ui/session/job_feed.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/live_sweep.hpp"
#include "ui/studio/project_controller.hpp"
#include "ui/studio/project_surfaces.hpp"
#include "ui/studio/set_list_view.hpp"
#include "ui/studio/store.hpp"
#include "ui/studio/write_guard.hpp"
#include "ui/shell/about.hpp"
#include "ui/shell/whats_new.hpp"
#include "ui/shell/commands.hpp"
#include "ui/kit/image_cache.hpp"
#include "ui/kit/image_cache_gpu.hpp"
#include "ui/shell/shell.hpp"
#include "ui/shell/usage_meter_logic.hpp"
#include "ui/workspace/create_workspace.hpp"
#include "app/live_mode.hpp"
#include "ui/workspace/perform_workspace.hpp"
#include "ui/workspace/show_setup_workspace.hpp"
#include "ui/workspace/render_workspace.hpp"
#include "ui/draft/draft_controls.hpp"
#include "ui/inspect/inspect_workspace.hpp"
#include "ui/workspace/inspect_editor.hpp"
#include "share/texture_share.hpp"

#include <webgpu/webgpu_cpp.h>
#include "core/error.hpp"
#include "core/file_watcher.hpp"
#include "core/log.hpp"

#include <chrono>
#include <functional>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <deque>
#include <memory>
#include <optional>
#include "directing/compiler.hpp"
#include "app/director_stills.hpp"
#include "ui/workspace/takes_list.hpp"
#include <map>
#include <string>
#include <utility>
#include <vector>

union SDL_Event;

namespace avgen::gpu {
class Context;
class ShaderLibrary;
} // namespace avgen::gpu
namespace avgen::rendering {
class SceneRenderer;
}
namespace avgen::platform {
class Window;
}
namespace avgen::ui {
class ImGuiLayer;
class ControlPanel;
struct FrameStats;
} // namespace avgen::ui

namespace avgen::rendering {
struct RenderStats;
} // namespace avgen::rendering

namespace avgen::rendering {
struct WorldPrep; // ADR-3452
}

namespace avgen::app {

struct AppOptions {
    std::optional<std::filesystem::path> audio;
    std::optional<std::filesystem::path> scene;
    std::optional<std::filesystem::path> environment;
    std::optional<std::filesystem::path> composition; // scene file (avgen-scene JSON)
    std::vector<std::pair<std::filesystem::path, bool>> shaders; // (file, isPost)
    std::optional<std::filesystem::path> project;      // load at start-up
    // ADR-066: compose a world from a recipe at start-up. The same path the World Builder
    // panel takes, reachable without a window so it can be rendered and diffed like anything else.
    std::optional<std::filesystem::path> generateRecipe;
    // Direct the camera from the loaded track's musical structure and the world's heroes, replacing
    // whatever camera automation the project carries (ADR-075).
    bool directCamera = false;
    // `--director k=v,...`: the Auto-director panel's settings, from the command line. The panel is
    // the only other way to set these, so before this flag nothing about the director could be
    // measured, reproduced or regression-tested without a human at a GUI.
    std::string directorSettings;
    // `--song-plan <file>`: the song plan Song Mode directs to (ADR-249), for a run whose project
    // does not carry one. The same reason `--director` exists: a mode that can only be reached
    // through a GUI is a mode nobody can measure, reproduce or regression-test.
    std::optional<std::filesystem::path> songPlan;
    // `--cut-report <file>`: after a Song Mode `--direct`, write the cut as JSON (ADR-923) -- every
    // shot's span, subject, arc and the reason for its duration -- for a generator to read.
    std::optional<std::filesystem::path> cutReport;
    // `--plan <file>` (ADR-929): a Director Plan -- set pieces among its items -- compiled into the
    // loaded project and installed exactly as an approved proposal is, before any `--director` cut,
    // so a Song Mode cut can see the set pieces it compiled. `--plan-report <file>` writes what it
    // did as JSON: every finding, what was left out, each set piece's nominal timeline. GV3's
    // generator consumes the engine through these two and `--save-project`.
    std::optional<std::filesystem::path> plan;
    std::optional<std::filesystem::path> planReport;
    // `--critic <path>` / `--critic-url <url>` (ADR-931): the Creative Critic the Director's
    // `director.evaluate` renders a scratch copy for; AVGEN_CRITIC / AVGEN_CRITIC_URL otherwise.
    std::optional<std::filesystem::path> critic;
    std::optional<std::string> criticUrl;
    std::optional<std::filesystem::path> saveProject;  // write on exit
    // `--save-scene <file>`: write the composition on exit, the symmetry `--save-project`
    // has always lacked. Needed by Song Mode (ADR-249), whose camera track lives in the
    // *scene* document (ADR-245) and therefore cannot be persisted by saving the project.
    std::optional<std::filesystem::path> saveScene;
    bool autoplay = false;
    std::optional<double> startAt; // --start-at: live editor only, seek before the first frame
    int frames = -1; // exit after this many frames (-1 = run until closed)
    std::uint64_t stressSeed = 0; // > 0: apply random UI-like actions every frame (crash reproduction)
    // Performance work (docs/application-performance.md). --ui-script drives the editor with a
    // repeatable interaction so "it feels sluggish" can be measured rather than described;
    // --profile-cpu prints the main thread's per-phase distribution on the way out.
    std::string uiScript;
    // --demo-out <dir> (ADR-2520): where `--ui-script c2demo|journey` writes its captures and summary (AVGEN_DEMO_OUT wins).
    std::optional<std::filesystem::path> demoOut;
    // ADR-2690: `--e2e <filter>` runs the Studio E2E suite (app/e2e/studio_e2e.hpp); `--e2e-out <dir>` is where its report,
    // captures and scratch projects go.
    std::string e2eFilter;
    std::optional<std::filesystem::path> e2eOut;
    // --ui-ab <arm>[:<arm>...]: the same idea as `--ab` (ADR-113), for the main thread's frame.
    // Each arm is a `--ui-script` spec, and the run cycles through them in blocks *inside this one
    // process*, so the columns of the report were measured against each other rather than against
    // a different run on a differently-loaded machine. docs/application-performance.md §3 rule 1
    // is the reason this exists rather than a shell loop over `--ui-script`.
    std::string uiAb;
    // A multiple of 60, and that is a requirement rather than a taste: the pointer arms repeat on a
    // 60-frame cycle (select, press, drag, release), so a block length that does not divide by it
    // hands an arm a cycle chopped in half -- measured, a 90-frame block gave the gizmo arm three
    // blocks in which it never completed a press, and the arm's own probe is what said so.
    int uiAbFrames = 120; // frames per block
    int uiAbBlocks = 4;    // passes over the whole arm list
    int uiAbSettle = 12;   // frames discarded after each switch: an arm must not be charged for
                           // the deferral, the resize or the first-use pipeline of its predecessor
    // The AI control plane (ADR-094, U-20). `--ai-prompt` runs one task at start-up with Claude Code on
    // the signed-in account; `--ai-script` runs the test build's fake `claude` with a script, so the
    // whole path -- the child, the attach endpoint, the relay, the tool runner, the transaction -- can
    // be run and diffed deterministically without an account or a network. The script replaces only
    // the model's judgement: every tool it calls is the real tool against the real engine.
    std::string aiPrompt;
    std::optional<std::filesystem::path> aiScript;
    float canvasScale = 1.0f; // --canvas-scale: the world's share of the canvas's pixels
    // --canvas-size WxH (ADR-2363): the editor canvas's render target pinned to exactly these pixels, whatever the
    // window and the dock layout; the picture is letterboxed into the canvas at that aspect. For measurement.
    std::optional<std::pair<std::uint32_t, std::uint32_t>> canvasSize;
    // --parked-clock ambient|frozen (ADR-2154): what Studio's world clock does while the transport is
    // parked. Ambient (the default) is the editor's behaviour before ADR-2154, byte for byte: the world
    // keeps breathing on the wall clock. Frozen holds renderTime, so a parked frame costs a static
    // frame. A headless run's Offline engine ignores it.
    TimePolicy parkedClock = TimePolicy::StoppedAmbient;
    // --adaptive-scale on|off, --live-quality <auto|ultra|high|medium|low|emergency> (ADR-1083):
    // override this machine's live quality setting for the run (`on` is auto, `off` pins Ultra).
    // Unset means "whatever this machine's settings say", which is what a person launching the
    // editor gets; a benchmark arm has to be able to state which mode it is measuring without
    // depending on how a settings file happens to be left (the reason `--preview-mode` exists).
    struct LiveQualityOverride {
        bool given = false;
        std::optional<LiveQualityLevel> pinned; // nullopt = automatic
    };
    LiveQualityOverride liveQuality;
    // --live-target <fps> (ADR-1080): the live frame-rate target for the run. 0 = use the setting.
    int liveTargetFps = 0;
    // --live-frame-cap <on|off> (ADR-1107): pace the live loop at the target. Unset = the setting.
    std::optional<bool> liveFrameCap;
    // --live-vsync-align <on|off|ms> (ADR-1609): place the paced frame's GPU end just before a vsync. Default on, with
    // the room the display needs learned from its pictures (ADR-3378). A number is that much fixed room instead, for
    // measuring how early a picture has to be done.
    std::optional<bool> liveVsyncAlign;
    std::optional<double> liveVsyncRoomMs;
    // --live-late-latch <on|off> (ADR-1610): with live input, the UI is built before the engine update. Default on.
    std::optional<bool> liveLateLatch;
    // --adaptive-floor <scale>: the lowest scale the ladder may reach (ADR-1024). 0 = use the
    // setting.
    float adaptiveFloor = 0.0f;
    // --live-aa <fxaa|off> (ADR-1024): the live viewport's FXAA floor. Unset = the setting in the
    // editor, and nothing on a headless run; set, it applies to either -- which is how a bench
    // measures what the editor shows.
    std::optional<bool> liveAntialias;
    // --supersample: an offline render's multiple of the output size (ADR-212). 1 = off, whatever the project asks for;
    // unset = the project's own.
    std::optional<float> supersample;
    // --particle-warmup: ADR-360's bounded particle warm-up, in frames. 0 = off, which is the
    // behaviour every render has had: a range that starts at t > 0 opens with empty particle pools
    // and the field blooms in over one lifetime. Set it to at least the longest particle lifetime
    // in the scene, in frames, and the head of the range holds what a full render would have held.
    std::uint32_t particleWarmUpFrames = 0;
    // --no-pre-roll: ADR-2235's quick-preview opt-out of the seek path's pre-roll (RenderSettings::preRoll).
    bool noPreRoll = false;
    // --sim-checkpoint-mb: ADR-1119's budget for simulation checkpoints, megabytes (default 512; 0 = none).
    std::uint64_t simCheckpointMb = 512;
    std::optional<std::string> aovs; // ADR-242: --aov, auxiliary passes beside the beauty frames
    // ADR-277: --post-stages, every intermediate the post chain rendered, as scene-linear EXRs.
    std::filesystem::path postStages;
    bool liftViewportLimits = false; // --viewport-matches-render: lift ADR-186's limits live too
    // --preview-mode: which of ADR-246's three canvas modes to open in. Unset keeps whatever the
    // settings file remembers, which is what a person's own session should do.
    std::optional<ui::PreviewViewMode> previewMode;

    bool profileCpu = false;
    std::optional<std::filesystem::path> profileCsv; // --profile-csv <file>: one row per frame
    // --latency: the interaction-latency report on exit. One record per interaction, not per frame;
    // see `src/core/interaction_latency.hpp` for why that is a different instrument rather than a
    // different view of the same one.
    bool latencyReport = false;
    std::optional<std::filesystem::path> latencyCsv; // --latency-csv <file>: one row per interaction
    // --latency-inject <kind>:<ms>. ADR-182's control: make a named interaction deliberately slower
    // by a known amount, inside the engine work it performs, and require the harness to see it.
    std::vector<std::pair<std::string, double>> latencyInject;
    bool headless = false;
    double offlineFps = 60.0;
    bool fpsGiven = false;
    std::optional<std::filesystem::path> capture; // PPM written after the last frame
    // The *editor*, captured: the swapchain after Dear ImGui has drawn into it, which is the only
    // surface the interface exists on. `--capture` re-renders the scene through `renderToImage` and
    // therefore shows the world with no interface over it -- which is why "I cannot see ImGui" has
    // been a standing limitation of every agent that has worked on this repository.
    std::optional<std::filesystem::path> captureUi;
    int captureUiFrame = 90;      // which frame to grab; late enough for a layout to settle
    // ADR-1392: `--open-sequence <a;b;...>` opens these one after another in this one process, every
    // `--open-every <n>` frames, through the same handlers the menus call -- so a carry-over between
    // projects, or memory that grows with every open, can be reproduced without a person clicking.
    // `lab:<key>` is Engineering Labs > <lab> (its fixture *and* its overlays), `example:<name>` is
    // File > Examples by its menu name, anything else is a path. The process memory is logged
    // before each open and after the last one.
    std::vector<std::string> openSequence;
    int openEvery = 60;
    bool captureUiQuit = true;    // exit once it is written, so a script is one command
    // Panels to bring to the front before the capture, in order, so a docked panel that shares a tab
    // bar with five others can be photographed. Names are the panel titles exactly as the View menu
    // spells them ("Sequence", "Auto-director", "Camera track"...).
    //
    // Focus rather than a layout change: a panel raised this way is the panel the user would see
    // after clicking its tab, in the layout they actually have, rather than one torn out of it.
    std::vector<std::string> captureUiPanels;
    // ADR-2298: Studio surfaces to open before the capture: `settings:<section>` (general, rendering, claude,
    // advanced), `account-menu`, and `sign-in:<label>` (starts that account's sign-in, as its button does).
    std::vector<std::string> captureUiOpen;
    // ADR-2293: the workspace to land in once the project opens ("overview" ... "advanced"); empty: the landing rules.
    // `advanced` with no project works in scratch mode. A capture with --capture-ui-panel implies `advanced`.
    std::string startWorkspace;
    // ADR-035: display one auxiliary target instead of the shaded frame; ADR-033/034: the quality
    // tier that scales shadow, occlusion and cluster sample counts.
    std::string debugTarget;
    // ADR-262. Comma-separated debug *overlays* (`beams`, `entityOrigins`, `entityBounds`,
    // `worldAxes`, `skeletons`, `entityIds`), as distinct from `--debug-target`'s auxiliary render
    // targets. They were reachable only from the World panel's Debug tab, which means they were
    // unreachable to `--render`, to `--headless` and to anybody diagnosing from a rendered frame --
    // which is every agent working on this repository and, for a filmed sequence, the owner too.
    std::string debugDraw;
    std::string qualityTier;
    // ADR-186: "tier" | "live" | "unlimited" -- which distance-based detail reductions a `--render`
    // runs under. Empty leaves whatever the project asked for.
    std::string renderLimits;
    // A/B attribution: comma-separated phases to switch off for this run
    // (shadows, ao, volume, post). Logged at start-up so a run's own output proves which arm it is.
    std::string disablePasses;
    // ADR-2200: the view the live renderer draws, `full` (default) or `draft`, with optional per-feature treatments
    // (`--draft-feature clouds=hidden`). A render job builds its own renderer and is never in Draft.
    std::string viewMode;
    std::vector<std::string> draftFeatures;
    // ADR-113, the A/B protocol. `abArm` names one phase to compare against the baseline by running
    // A/B/A/B *in this process* -- interleaved, so a machine that drifts during the session charges
    // the drift to both arms instead of to the change. Cross-session comparison is not offered:
    // the audit found two Glowmere figures 28% apart that run-to-run variance cannot explain, so a
    // number from a previous run of this program is not a baseline.
    std::string abArm;
    int abBlocks = 2; // A/B pairs; one pair cannot show whether the difference held
    // ADR-1809: `--live-frame`. The headless benchmark (and so `--ab`) renders the frame the live editor renders --
    // the live sky schedule, velocity on demand, compiled materials, pipeline deferral (`installLiveRenderModes`) --
    // instead of the offline frame. Off by default: `--headless` is the offline engine, and an A/B for an offline
    // decision must keep measuring the offline frame.
    bool liveFrame = false;
    // ADR-142: quality arms (ADR-117) applied to an *ordinary* run, comma separated, so that a
    // frame can be captured and looked at under the same arm the A/B timed. Spec 50 requires a
    // quality reduction be inspected and not only timed, and until this existed an arm could only
    // be reached inside `--ab`, which captures nothing.
    std::string qualityArms;
    // Where to write the machine-readable record of this run. The human log is unchanged.
    std::optional<std::filesystem::path> benchJson;
    // ADR-114: compute froxel-grid occupancy every frame. CPU work inside the measured frames, so
    // it perturbs the wall clock and the record it writes says so.
    bool clusterStats = false;
    // Offline rendering (1.0): --render <dir|video file>, --range a:b, --codec, --quality, --queue <file>
    std::optional<std::filesystem::path> render;

    // ---- path tracer (ADR-351) -----------------------------------------------------------------
    //
    // Spelled like `--render`, deliberately: `--pathtrace <out.exr>` takes the output path the same
    // way, sets headless the same way, and borrows `--width`/`--height` rather than introducing a
    // parallel size vocabulary. The flags that are genuinely new are the ones a rasteriser has no
    // equivalent for -- samples per pixel, path depth, and the seed.
    std::optional<std::filesystem::path> pathtrace;
    // ADR-2256: the hybrid renderer (traced-opaque mode) -- `--render`'s output kinds, the trace's `--pt-*` settings.
    std::optional<std::filesystem::path> hybrid;
    // Optional, and every one of them, because the project now carries a `pathtrace` block and a
    // flag has to be distinguishable from its own default to override it (ADR-366). This is the
    // shape `renderSettingsFromOptions` already had: start from what the project says, then apply
    // what the command line asked for. Before, `--pathtrace out.exr` on a project authored at 512
    // samples silently traced 32, because 32 was a struct default nobody had typed.
    std::optional<std::uint32_t> ptSamples;
    std::optional<std::uint32_t> ptDepth;
    std::optional<double> ptSeconds;
    std::optional<std::uint64_t> ptSeed;
    std::optional<unsigned> ptThreads;
    std::optional<bool> ptDenoise;
    std::optional<bool> ptAovs;
    std::optional<bool> ptProbe;
    bool ptRebuildBvh = false;
    bool noSupervise = false;    // ADR-2701: do not re-run a sequence render after a GPU failure
    bool resume = false;         // ADR-2492: --hybrid to an image sequence starts at the first frame not on disk   // ADR-583's control arm: no BVH reuse across a traced range
    std::optional<std::filesystem::path> queue;
    std::optional<double> rangeStart, rangeEnd;
    std::optional<std::string> codec;
    std::optional<RenderOutput> renderOutput; // --output png|exr|video
    // `--render-preview`: force ADR-320's frame preview on for this session, whatever the settings
    // file remembers. Same reason `--preview-mode` exists and is written the same way -- a capture
    // or a benchmark has to be able to say which state it is photographing rather than depending
    // on how this machine's settings happen to be left.
    bool renderPreview = false;
    std::optional<int> quality;
    std::optional<std::uint32_t> renderWidth, renderHeight;
    // Live control (1.1): --input [device], --osc-port <n>, --list-audio-devices, --list-midi
    std::optional<std::string> input;
    // ADR-1025: live Sonic input. --live turns it on in the editor; --midi sets the MIDI source filter for this
    // run; --sonic-live-log writes one row per frame (host times and the sonic/notes/timbre/visual signals).
    bool live = false;
    // ADR-1026: --start-projection presses the Live panel's Start projection on the first frame.
    bool startProjection = false;
    std::optional<std::string> midi;
    std::optional<std::string> sonicLiveLog;
    // ADR-1070: the live sky's lighting rebuilds a second, at most (0 = the ADR-233 deferral alone,
    // the behaviour before; the background then reads the cube).
    double liveSkyRateHz = 2.0;
    // --live-capture <dir>: every Nth live frame re-rendered at a small size into <dir> as PPM, with frames.csv
    // (frame, host ns). For review clips of a live session; it costs frame time, so not in a latency run.
    std::optional<std::string> liveCapture;
    int liveCaptureEvery = 2;
    std::uint32_t liveCaptureWidth = 960, liveCaptureHeight = 540;
    std::optional<int> oscPort;
    // ADR-2133: `--osc-bind <addr>` (the interface; default 127.0.0.1) and `--no-osc`.
    std::optional<std::string> oscBind;
    bool noOsc = false;
    // ADR-2132: `--drop-pinned-overrides` -- with --save-project, leave out values that only repeat the scene's.
    bool dropPinnedOverrides = false;
    bool listAudioDevices = false;
    // ADR-1522: `--input-meter <device> [seconds]` -- every input channel's level once a second, then exit. The
    // hardware check: move a signal from input to input and watch which channel answers.
    std::optional<std::string> inputMeter;
    std::optional<std::vector<audio::InputSource>> inputSources; // ADR-1521: --input-sources
    double inputMeterSeconds = 20.0;
    bool listMidi = false;
    // The Engineering Lab Suite (ADR-261). `--labs` prints the registry and exits; `--lab-case`
    // resolves `<lab>:<number>` into the flags the case is equivalent to, which is why almost
    // nothing downstream of `parseArgs` knows a lab case exists -- by the time the options leave
    // the parser a case has become a project, a size, a tier and a set of arms.
    bool listLabs = false;
    std::optional<labs::LabCase> labCase;
    // ADR-2231: `--camera <name>` / `--camera-pose ex,ey,ez,ax,ay,az[,fov]`, or a lab case's camera. Applied to every
    // path that draws: the render job (RenderSettings::camera), the headless loops, the live profile and the editor's
    // viewport. Film unless asked.
    RenderCamera camera;
    // ADR-902: `--audit-routes <out.json>` loads --project headless (no window, no GPU), writes the
    // route/track/effect liveness report to the file ("-" = stdout) and exits.
    std::optional<std::filesystem::path> auditRoutes;
    // ADR-3413: `--export-project <Name.avgen>`, with --project: a copy for sharing, headless with no GPU
    // (app/project_export_cli.hpp). `exportOrder` is Studio's own export in a second process.
    std::optional<std::filesystem::path> exportProject;
    exporting::Boxes exportBoxes;
    std::optional<std::filesystem::path> exportOrder;
    // ADR-927: `--propose-reactivity <out>`, with --project: the Director's default reactivity
    // proposal as a document a generator can read, edit and install; headless, no GPU.
    std::optional<std::filesystem::path> proposeReactivity;
    // ADR-1020: `--sonic-trace <out.csv>`, with --project: the Sonic Garden's signals per frame; headless, no GPU.
    std::optional<std::filesystem::path> sonicTrace;
    bool traceFinals = false; // ADR-1602: --trace-finals, with --sonic-trace: every route target's final value too
    std::vector<std::string> outputs; // --output <display>[:fullscreen|:WxH]
    std::optional<std::string> syphon; // --syphon <name>
    std::optional<std::string> example; // --example <name>
    std::optional<std::string> ndi;    // --ndi <name>
    std::uint32_t width = 1440;
    std::uint32_t height = 900;
    // Whether --size was given. Without it the editor opens maximised (ADR-076); with it the size
    // asked for is the size you get, because --size is how a screenshot or a bug report is made
    // reproducible and a window that silently ignored it would not be.
    bool sizeGiven = false;
    log::Level logLevel = log::Level::Info;
    bool showHelp = false;
    // ADR-1090: `--live-profile` and its own flags (app/live_profile.hpp). Enabled = profile and exit.
    LiveProfileOptions liveProfile;
};

Result<AppOptions> parseArgs(int argc, char** argv);
std::string usageText();

class DemoDriver;
namespace e2e {
class Driver;
}

class TakeControl;
class TakePlayback;

class StartSplash;

class Application {
public:
    Application();
    ~Application();
    // ADR-3454: before init(). The splash this start is behind; and whether the person quit while it was up.
    void setStartSplash(StartSplash* splash) { startSplash_ = splash; }
    [[nodiscard]] bool quitDuringStart() const { return bootQuitRequested_; }
    [[nodiscard]] Result<void> init(const AppOptions& options, const std::filesystem::path& executablePath);
    int run();

private:
    double lastEngineUpdateMs_ = 0.0; // CPU cost of rebuilding the scene, per frame
    int runLive();
    int runHeadless();
    // ADR-1090: `--live-profile`. Headless: its own fixed-step loop (app/live_profile_run.cpp). Live: the editor loop
    // runs as always and hands each frame to `noteLiveProfileFrame`, which ends the run when measurement is done.
    int runLiveProfileHeadless();
    // ADR-1809: the renderer modes that make a frame the live editor's rather than an offline render's. One function,
    // called by the live editor, the live profiler and a `--live-frame` benchmark, so the three cannot drift apart.
    void installLiveRenderModes();
    struct LiveProfileSession;
    std::unique_ptr<LiveProfileSession> liveProfileSession_;
    bool compiledMaterialsSeen_ = false; // ADR-1493: the last frame's compiled-materials state, for the controller
    void beginLiveProfile();
    // Returns false when the profile is finished and the loop should end.
    bool noteLiveProfileFrame(const LiveProfileFrame& frame);
    int finishLiveProfile();
    void fillLiveProfileResources(LiveProfileRecord& record, const std::vector<rendering::RenderStats>& stats);
    void fillLiveProfileConditions(LiveProfileRecord& record, bool live);
    // Stage 5 groundwork (data only): per-entity projected area, distance and hero flag.
    void fillLiveProfileEntities(LiveProfileRecord& record);
    int writeLiveProfile(LiveProfileRecord& record);
    // ADR-1110/1111: Phase 5 on the headless loop -- ORIGINAL vs OPTIMIZED (--compare) and the search (--optimize).
    // `step` renders one frame (an image when asked), `restart` puts the fixed-step clock back at a piece time.
    struct LiveAbDriver {
        std::function<bool(LiveProfileFrame&, std::optional<gpu::Image8>*)> step;
        std::function<void(double)> restart;
        double startPiece = 0.0;
        rendering::QualitySettings base;          // what the profile measured (the project's ceilings included)
        rendering::QualitySettings withoutCeilings; // the same level without the project's ceilings
    };
    int runLivePhase5(LiveProfileRecord& record, const LiveAbDriver& driver);
    std::filesystem::path executablePath_;
    std::chrono::steady_clock::time_point initStart_{};
    // ADR-1100/1101: the Performance panel's Live Performance section, fed from the frames the editor rendered.
    void wireLivePerformancePanel();
    void notePerformanceFrame(const LiveProfileFrame& frame);
    std::deque<LiveProfileFrame> perfFrames_;
    std::deque<rendering::RenderStats> perfStats_;
    std::uint64_t perfFramesSeen_ = 0;
    LiveProfileRecord perfRecord_;
    // ADR-1090: the profile's output size for the projection window, in points (never written to the settings file).
    std::uint32_t projectionWidthOverride_ = 0, projectionHeightOverride_ = 0;
    void loadAudio(const std::filesystem::path& path);
    // Asks for `path` to be opened at the top of the next frame, so the canvas can say so first.
    // See the note at the definition for why the load itself stays on the main thread.
    void loadAny(const std::filesystem::path& path);
    // A file dropped on the window while Create shows an open project: it is an attachment for the next message, not
    // something to open. False when it is not (another workspace, no project folder, or a project file).
    bool attachDropped(const std::string& path);
    // ADR-3425: whether the agents can work on the open project, for Create's message box.
    [[nodiscard]] ui::workspace::AgentAccess agentAccess();
    std::string accessFolder_; // the folder `accessFolderClosed_` was asked of
    bool accessFolderClosed_ = false;
    bool accessFolderTooWide_ = false;
    std::string accessOutsideKey_;
    ui::workspace::AgentAccess accessOutside_;
    // ADR-3412: a file handed to the app, by a drop on the window or by Finder. A project goes the way File > Open goes.
    void takeHandedFiles(const std::vector<std::string>& arrived);
    void takeHanded(const std::string& path);
    std::vector<std::string> handedAtStart_; // arrived before Studio could open anything
    void servicePendingOpen();
    // The blocking half of `loadAny`.
    void performOpen(const std::filesystem::path& path);
    // `loadAny` past the unsaved-changes gate: remember the request and paint "Opening ..." first. A project is then
    // prepared on a worker while this one keeps running (ADR-3072). `recheckEdits`: whether an edit made to the open
    // project while the new one prepares asks the unsaved-changes question again before the swap (a set-list cue does
    // not: a cue never prompts).
    void beginOpen(const std::filesystem::path& path, bool recheckEdits = true);
    std::optional<std::filesystem::path> pendingOpen_;
    // ---- ADR-3072: the background open ----
    // The prepare for `pendingOpen_`, while it runs and until the commit takes its products.
    std::unique_ptr<ProjectPrepare> prepare_;
    // Prepares replaced or abandoned before they finished: cancelled, joined once they have (never on this thread
    // while they run).
    std::vector<std::unique_ptr<ProjectPrepare>> retiredPrepares_;
    std::uint64_t prepareGeneration_ = 0;  // the engine's project generation when the prepare started
    std::uint64_t prepareRevision_ = 0;    // the open project's revision when the prepare started
    bool prepareRecheck_ = true;
    std::chrono::steady_clock::time_point openRequestedAt_{};
    void startPrepare(const std::filesystem::path& path, bool recheckEdits);
    void retirePrepare();
    void reapPrepares(bool wait);
    // The swap: the prepared products into the engine, then the load (`performOpen`) on this thread.
    void commitOpen(const std::filesystem::path& path);
    // Studio's project.open (ProjectHooks::prepareOpen): its own prepare, and the continuation that issues the call.
    std::unique_ptr<ProjectPrepare> studioPrepare_;
    std::function<void(bool)> studioOpenThen_;
    std::uint64_t studioPrepareGeneration_ = 0;
    std::uint64_t studioPrepareRevision_ = 0;
    void serviceStudioOpen();
    // A file that may be a project document (a .json that is not a recipe): the only kind of open that is prepared.
    [[nodiscard]] static bool isProjectDocument(const std::filesystem::path& path);
    // ADR-1392: `--open-sequence`, one item per `--open-every` frames, through the menus' own handlers.
    void serviceOpenSequence(int framesRendered);
    std::size_t openSequenceNext_ = 0;

    // ---- unsaved changes (ADR-440) --------------------------------------------------------------
    //
    // Every path that discards the current project goes through `requestClose`: File > New, File >
    // Open, Open Recent, Examples, Engineering Labs, a project dropped on the window, and quit. A
    // prompt on one path and not another is worse than none, because it teaches that the
    // application protects you.
    //
    // `closeGate_` holds only the state machine (see ui/unsaved_changes.hpp); `pendingClose_` holds
    // the effect, because performing a close touches the engine, the window and the panel and a
    // gate that could do any of that could not be tested without all three.
    ui::UnsavedChangesGate closeGate_;
    std::function<void()> pendingClose_;
    // True while `pendingClose_` is a quit, so the frame loop can leave after the modal has been
    // answered. `events.quit` cannot carry it: the event is a per-frame local and the answer
    // arrives at least one frame later.
    bool quitting_ = false;
    // Asks to discard the current project. Runs `action` immediately when there is nothing to lose,
    // and otherwise raises the modal and remembers it. Returns true when `action` has already run.
    // A close, quit or open asked for while the person's save was being written.
    struct CloseAfterSave {
        ui::CloseIntent intent{};
        std::function<void()> action;
        std::filesystem::path path;
        std::shared_ptr<const SaveTicket> ticket;
    };
    CloseAfterSave closeAfterSave_;
    bool requestClose(ui::CloseIntent intent, std::function<void()> action,
                      const std::filesystem::path& path = {});
    // Draws the modal and applies the answer. Called from inside the ImGui frame.
    void serviceCloseGate();
    // ADR-3455: the renders a quit would cut short, and what a quit from the system or the window does.
    [[nodiscard]] ui::RenderWork quitRenderWork() const;
    void handleQuitEvent();
    bool keepRecovery_ = false; // the system took Studio down with unsaved work
    // True when opening `path` would replace the current project rather than add to it. A .wav, a
    // .hdr or a .wgsl modifies the open project; a project document replaces it.
    [[nodiscard]] static bool opensADifferentProject(const std::filesystem::path& path);
    // Writes the project, reporting whether anything reached the disk. Shared by Cmd-S and by the
    // modal's Yes, so the two cannot disagree about what a successful save is.
    void saveProjectTo(const std::filesystem::path& path);
    // Save As on behalf of the modal: the native dialog is asynchronous, so the gate stays in
    // `AwaitingSave` until its callback arrives and a cancel there cancels the whole close.
    void saveProjectAsForGate();
    // The window title, with the project name and an unsaved marker. The prompt is the last line of
    // defence, not the only signal.
    void refreshWindowTitle();
    // Anything that touched the application since the last save, load or close -- a widget, a drop.
    // Not a dirty flag: it never decides that something changed, only whether a difference the
    // close's on-demand comparison finds, and that no revision recorded, could be the user's
    // (`Engine::compareWithSaved`, ADR-440/2154).
    ui::TouchWindow dirtyTouches_;
    // ADR-2154: once per frame, an integer comparison -- `revisions().dirty()` -- that keeps the title's
    // marker current. It never serialises the project.
    void sampleProjectDirtyIfIdle();
    bool titleShowsDirty_ = false;
    void rememberProject(const std::filesystem::path& path); // recent list + window title
    // Input diagnostics (AVGEN_UI_SELFTEST=1): raw SDL mouse events seen this run.
    std::uint64_t uiMotionEvents_ = 0;
    std::uint64_t uiButtonEvents_ = 0;
    std::uint64_t uiFilteredEvents_ = 0;
    bool uiSelfTestEvents_ = false;
    // The newest input event consumed this frame, on SDL's nanosecond clock. Subtracting it from
    // the clock at present time gives input-to-present latency, which is the number "the UI feels
    // sluggish" is actually about -- a frame rate says how often the picture changes, not how old
    // the picture is. Zero when no input arrived this frame.
    std::uint64_t newestInputNs_ = 0;
    // A resize that arrived during the late input pump, i.e. after this frame's surface was
    // already configured and its image already acquired. It has to be carried to the next
    // frame rather than acted on here, and carried explicitly: the FrameEvents that held it
    // is a per-frame local, so without this the resize would simply be dropped.
    bool pendingResize_ = false;
    std::map<std::uint32_t, std::uint64_t> uiEventTypes_;
    // Offline rendering: settings from the project + CLI overrides; a job runs to completion
    // headless, or a few frames per UI frame in the live app.
    [[nodiscard]] RenderSettings renderSettingsFromOptions() const;
    // ADR-066: load a recipe, compose it and install it. Runs the composition inline rather than
    // through the job system because at start-up there is no frame to keep responsive, and blocking
    // for the tens of milliseconds this takes is simpler than deferring it a frame.
    [[nodiscard]] Result<void> generateWorldFromRecipe(const std::filesystem::path& path);
    // Opens anything: a project, a composition, a mesh, a shader -- or a world recipe, which is
    // generated rather than loaded and so cannot go through `Engine::loadFile`.
    [[nodiscard]] Result<void> openAny(const std::filesystem::path& path);

    // ADR-2165: one of the command line's render jobs (--render, --queue), on Studio's EngineHost. `project` is loaded
    // when the job reaches the front of the host's queue; a relative output resolves against the project file's own
    // folder. Returns the job's id in `studioJobs_`, or the refusal. The Render workspace's renders are `render.start`.
    [[nodiscard]] Result<std::string> submitRenderJob(const std::filesystem::path& project, RenderSettings settings,
                                                      int maxFramesPerStep);
    // ADR-2165: headless --render and each --queue entry: submits, steps the host to the end, logs progress as
    // RenderJob::run did, and returns today's exit codes (2: did not start; 7: failed; 5: failed with GPU errors).
    [[nodiscard]] int runRenderToEnd(const std::filesystem::path& project, RenderSettings settings,
                                     const std::string& label);
    // ADR-2167: the show's facts, read from the frame's own state.
    [[nodiscard]] api::ShowState currentShowState() const;
    // ADR-2204: Studio's viewport as the API sees it (view.get_state, view.set_mode, render camera "viewport").
    class StudioViewHost final : public api::ViewHost {
    public:
        explicit StudioViewHost(Application& app) : app_(app) {}
        [[nodiscard]] api::ViewState viewState() const override;
        [[nodiscard]] std::optional<ai::ToolError> setViewMode(const api::ViewRequest& request) override;
        [[nodiscard]] std::optional<api::ViewportPose> viewportCamera() const override;

    private:
        Application& app_;
    };
    // Applies a view request to the renderer and the parked clock (Studio's own switch calls it too).
    void applyView(const api::ViewRequest& request, api::ViewReason reason);
    // Every frame: an audience opening (output, share, performance mode) forces Full while in Draft.
    void tryNewShaders(); // ADR-3500: the short timed run of shaders that came with a project
    std::string allowLeftOut(const std::string& kind); // ADR-3500: the person's Allow; "" when done
    void enforceViewForShow();
    [[nodiscard]] Result<void> initLiveRenderer();
    [[nodiscard]] Result<void> validateRendererOptions() const;
    int runQueue(const std::filesystem::path& queueFile);
    // Outputs (1.2): keeps the offscreen final texture sized to the main window, (re)opens the
    // output windows from the engine's project block, and stores them back before saves.
    // `--debug-draw`'s list onto the World panel's own switches, which is where the overlays live
    // and where both the live and the offline frame loops read them from. Fails on an unknown name
    // rather than ignoring it: a diagnostic switch that silently did nothing is the defect this
    // repository keeps shipping, and it is worse than no switch at all.
    [[nodiscard]] Result<void> applyDebugDraw();
    // The overlays this frame should draw. The World panel's switches when there is a panel; the
    // `--debug-draw` set when there is not -- which is every headless render, and which is exactly
    // the case the overlays were previously unreachable in.
    [[nodiscard]] const rendering::DebugViewOptions& debugOptions() const;
    [[nodiscard]] Result<void> ensureFinalTexture(std::uint32_t width, std::uint32_t height);
    // ADR-320. Collects the newest frame the running render has tapped and puts it on the Render
    // panel. Called once per UI frame beside the job's step, and does nothing at all when the
    // toggle is off -- which is the default, and which is why a render with the panel closed is
    // the same render it always was.
    void serviceRenderPreview();
    void servicePreviewFrame();
    // ADR-764: the Director panel's preview stills, rendered from a scratch copy between frames.
    void serviceDirectorStills();
    // ADR-1025: keeps live Sonic input matched to this machine's settings (the remembered audio input and MIDI
    // source, the smoothing) and writes the --sonic-live-log row. Once per frame, after the engine update.
    void serviceLiveSonic();
    void writeLiveSonicLog(std::uint64_t presentNs, double gpuMs);
    bool liveSonicWasOn_ = false;
    // ADR-3444: what a show opens and puts back. Made on first use.
    [[nodiscard]] LiveShow& liveShow();
    std::unique_ptr<LiveShow> liveShow_;
    std::unique_ptr<std::ofstream> liveLog_;
    std::vector<std::pair<std::string, signals::SignalId>> liveLogColumns_;
    // ADR-1605, --trace-finals with --sonic-live-log: every route target's final, by path and component (looked up
    // by path each row, so a reload cannot leave a dangling parameter behind).
    std::vector<std::pair<std::string, std::size_t>> liveLogFinals_;
    std::uint64_t liveLogFrames_ = 0;
    // ADR-1609: the paced display's vsync, the frame's lead (start -> GPU end) and the phase shift last applied.
    std::unique_ptr<platform::VsyncClock> vsyncClock_;
    int vsyncDisplayIndex_ = -2;
    LiveLeadEstimate liveLead_;
    core::FrameLaps laps_; // AVGEN_SLOW_FRAME_MS: where a slow frame went
    double slowFrameProcessorWait_ = 0.0;
    // ADR-3378: how early the compositor needs a picture, learned per window, display and full-screen state.
    PresentLimit presentLimit_;
    std::uint64_t liveFrame_ = 0; // the frame being drawn, numbered for its GPU time
    double liveSubmittedMs_ = 0.0; // when it went to the GPU, on the host clock the display times are on
    struct LimitFor {
        const platform::PresentTimes* times = nullptr;
        double refreshHz = 0.0;
        int display = -2;
        bool fullscreen = false;
        std::uint64_t given = 0; // pictures handed over by the end of the last frame
        double saidMs = 0.0;     // the limit the log last gave
    } limitFor_;
    void learnPresentLimit(const platform::Window* seen, const std::vector<platform::PresentTimes::Shown>& shown,
                           double refreshHz);
    double lastVsyncShiftMs_ = 0.0;
    bool lastLateLatch_ = false; // ADR-1610: this frame built its UI before the update
    std::unique_ptr<std::ofstream> liveCaptureIndex_;
    std::uint64_t liveCaptureFrames_ = 0;
    void captureLiveFrame(const FrameTime& time);
    rendering::DebugViewOptions cliDebug_{}; // `--debug-draw`, for the windowless path
    // ADR-1390: the one place the editor's per-project view state is reset. `projectSwitch_` notices that the engine
    // opened a different project (however it was asked to) and says which overlays the new one opens with;
    // `resetProjectViewState` applies them and resets everything else the editor holds about the project it replaced.
    ProjectSwitch projectSwitch_;
    void serviceProjectSwitch();
    void resetProjectViewState(rendering::DebugViewOptions overlays, bool fromLab, bool keepHistory = false);
    void applyOutputsFromProject();
    void storeOutputsToProject();
    // ADR-1026: the Live panel's projection. Start/stop from the panel; serviceProjection once per frame before the
    // outputs present (it keeps the picture's scaling, and stops when the window is closed or its display is
    // unplugged). ADR-1088: it projects the open project; nothing is loaded or switched on for it.
    void startProjection();
    void stopProjection();
    void openProjectionWindow();
    void serviceProjection();
    // ADR-3459: the projection is black with the logo until the scene is ready. Once a frame, after serviceProjection.
    void serviceOpening();
    void coverProjection();
    void startWithScene();
    [[nodiscard]] ShowOpening::Facts openingFacts() const;
    // The frame as an output that is given a texture shows it now: the scene's, or with the opening mixed in.
    [[nodiscard]] wgpu::Texture openingPicture();
    // Takes (ADR-3336): Record and Stop are the person's, in Perform. A take ends and is kept when the show does.
    void toggleRecording();
    void serviceTakes();
    [[nodiscard]] ui::workspace::RecordFacts recordFacts();
    // ADR-1080/1083: the live quality ladder. `liveQualitySettings` is what the controller should be
    // configured with now (this machine's settings, the run's flags, the project's hint);
    // `serviceLiveQuality` reconfigures it when that moved and applies the rung in force.
    [[nodiscard]] InteractiveResolutionSettings liveQualitySettings() const;
    [[nodiscard]] std::optional<LiveQualityLevel> livePinnedQuality() const;
    [[nodiscard]] std::optional<QualityProfile> liveQualityProfile() const;
    void serviceLiveQuality();
    Projection projection_;
    ShowOpening opening_;
    bool playWithScene_ = false;   // a transport Start projection starts, and a recording asked for under the logo:
    bool recordWithScene_ = false; // both begin when the scene begins to come
    double lastFrameCostMs_ = 0.0;
    std::unique_ptr<rendering::OpeningMix> openingMix_;
    SetList setList_;                               // ADR-2425: the performer's own projects, in play order
    ui::workspace::TakesShelf takesShelf_;
    std::unique_ptr<TakePlayback> watching_;        // a take being played in Studio
    bool watchingClosedInput_ = false;              // live input was on, and comes back at Stop
    std::string watchProblem_;
    std::optional<ResponseCarry> carryResponse_;    // ADR-1063: the performer's response, across a switch
    std::optional<std::filesystem::path> resumePlayAfterSwitch_; // ADR-1342: the switched-to scene to start playing
    void switchLiveScene(int index);
    // ADR-2425: the one door to a cue. Refuses a source that is not the person (an agent, another session) and an entry
    // whose file is gone; otherwise switches. Returns whether it switched.
    bool cue(const CueRequest& request);
    void setListChanged();      // the list was edited: saved, the legacy panel's labels refreshed
    [[nodiscard]] ui::studio::SetListView setListView() const;
    [[nodiscard]] std::filesystem::path takesFolder() const;
    [[nodiscard]] ui::workspace::TakesView takesList(); // the project's takes, for Show setup and Perform
    [[nodiscard]] ui::workspace::TakesHost takesHost();
    [[nodiscard]] std::string takePlayRefusal() const;
    // Watching a take (ADR-3337). `playTake` returns why it cannot, or nothing.
    [[nodiscard]] std::string playTake(const std::string& name);
    void serviceTakePlayback();
    void stopTakePlayback();
    void followTakeReload(); // the engine loaded the project again: the interface follows, keeping Undo
    void drawTakePlayback();
    void serviceLiveScenes();
    std::vector<ProjectionDisplay> projectionDisplays_;
    std::chrono::steady_clock::time_point projectionLastScan_{};
    void applyShare(const std::string& kind, const std::string& name); // "syphon" | "ndi" | "off"
    Result<void> captureFrame(const FrameTime& time, const std::filesystem::path& path);
    // Set once `--capture-ui` has written its file, so the loop leaves after the frame it captured
    // has been presented rather than in the middle of it.
    bool uiCaptureDone_ = false;
    bool uiCaptureFailed_ = false; // --capture-ui read nothing or a blank picture: exit 9

    AppOptions options_;
    RecentFiles recent_{{}};
    // ADR-2165: the RenderJob of a command-line render once Studio's host has started it (runRenderToEnd logs its
    // progress). The job itself is the host's.
    std::shared_ptr<RenderJob> job_;
    // An API render's RenderJob (render.start: the Render workspace's, the assistant's), held for its frame view only and
    // dropped once the host has let the job go. Reset beside `job_` in the destructor.
    std::shared_ptr<RenderJob> apiJob_;
    // ADR-2165: Studio's host -- over `engine_` -- with the GPU device and shaders the live renderer is built from,
    // the render jobs (--render, --queue, the Render workspace's and the assistant's render.*), and the show's GPU lock.
    StudioViewHost viewHost_{*this}; // ADR-2204; declared before host_, which points at it, so it outlives it
    std::unique_ptr<api::EngineHost> host_;
    api::ViewReason viewReason_ = api::ViewReason::None;     // why the view is what it is
    api::ViewClock draftClock_ = api::ViewClock::Frozen;     // the parked clock asked for in Draft
    std::optional<TimePolicy> policyBeforeDraft_;            // restored on leaving Draft
    GpuRenderBackend* gpu_ = nullptr; // host_'s backend
    // The command line's job records; the operator's and the assistant's are their sessions'.
    std::shared_ptr<api::JobTable> studioJobs_ = std::make_shared<api::JobTable>();

    // ADR-364: how many frames the viewport has NOT drawn the world in, over the life of
    // this process. Shown in the Render workspace, because a count that stays at zero while a
    // render runs is how a person finds out the suspension is not working.
    std::uint64_t viewportFramesSuspended_ = 0;
    bool viewportWasSuspended_ = false;
    std::uint64_t viewportSuspendedAtStart_ = 0;
    // ADR-186's limits, lifted in the viewport as well as in a render. A working default of false
    // because lifting them costs real frame time on a wide shot -- which is the whole reason live
    // playback has them -- but the editor showing a different world from the deliverable is a
    // worse trap than a slower editor, so it is one checkbox away.
    bool liftViewportLimits_ = false;
    bool viewportSuspended_ = false; // this frame's policy, for the Render workspace's line
    // ADR-320: the frames the running render writes, Render's "Show each finished frame" (its `enabled` is the
    // switch, remembered in the settings file).
    ui::RenderFramePreview renderPreview_;
    // ADR-320's upload target: ONE 512x512 RGBA8 texture, created on the first frame that needs it
    // and then written into in place for the life of the process. Not resized per render and not
    // recreated per frame: ImGui's WGPU backend caches a bind group per texture id, and the only
    // way to release those is `ImGui_ImplWGPU_InvalidateDeviceObjects`, which throws away the
    // pipeline and the font atlas too. A preview caps at 480 px on its long axis, so every frame
    // any output shape can produce fits in one corner of this and the view is given the uv.
    wgpu::Texture renderPreviewTexture_;
    wgpu::TextureView renderPreviewView_;
    std::optional<std::pair<std::string, directing::Compilation>> pendingStills_;
    std::unique_ptr<StillsSession> stillsSession_;
    std::uint32_t stillsSlots_ = 0; // atlas slots filled for the current request
    std::string stillsPhase_;       // the last phase logged, so each is logged once
    wgpu::Texture stillsTexture_;
    wgpu::TextureView stillsView_;
    RenderJob::FramePreview renderPreviewFrame_;
    std::uint64_t renderPreviewJobId_ = 0; // which job the panel's frame came from (never an address)
    std::unique_ptr<rendering::OutputMapper> mapper_;
    OutputManager outputs_;
    share::TextureShare share_;
    wgpu::Texture finalTexture_;
    wgpu::TextureView finalView_;
    std::uint32_t finalWidth_ = 0;
    std::uint32_t finalHeight_ = 0;
    std::unique_ptr<platform::Window> window_;
    // ADR-2165: the host's (host_ owns them); null in a headless run that renders nothing itself.
    gpu::Context* context_ = nullptr;
    gpu::ShaderLibrary* shaders_ = nullptr;
    std::unique_ptr<rendering::SceneRenderer> renderer_;
    // The selected entity's recent transforms, cameras and screen positions (forensics 4.3/9.3).
    // Recorded here rather than in the renderer because it is a *reading* of frames, not part of
    // drawing one: the renderer publishes its diagnosis, and this keeps the last few seconds of it
    // so "did it move or did the camera" has an answer.
    rendering::TransformHistory transformHistory_;
    // The 2D composition over the finished frame (ADR-083). Installed on the renderer as its one
    // overlay hook; fed the engine's layer stack and timeline clock once per frame.
    std::unique_ptr<rendering::CompositionRenderer> compositor_;
    std::unique_ptr<ui::ImGuiLayer> imgui_;
    // The application's one edit history, clipboard and action dispatch (ADR-101). Owned here
    // rather than by any editor: an editor that owns a history can only answer for its own edits,
    // and the user's question is "take back the last thing I did".
    EditSystem edits_;
    // Bridges the AI control plane's transactions into the one history (ADR-101). Declared after
    // `edits_` and before `ai_`, so it outlives the control plane that points at it.
    std::unique_ptr<EditHistoryTransactionSink> aiEditSink_;
    // ---- the operator session (ADR-2268, Studio UI overhaul decision O1) ----
    // The person's own Session on `host_`, beside the assistant's, with its own history sink over the same `edits_`:
    // one undo history. Every new panel calls the engine through `operatorClient_`; `store_` is the state they share.
    // Built with the window (a headless run has no person at it); torn down before the control plane.
    std::unique_ptr<ui::session::OperatorSession> operator_;
    std::unique_ptr<ui::session::SessionClient> operatorClient_;
    std::unique_ptr<ui::session::InfoPoller> operatorPoller_;
    ui::session::JobFeed jobFeed_;
    std::unique_ptr<ui::studio::StudioStore> store_;
    // ADR-2423 (E-4): the viewport gizmo's Session half, on the operator's client, bound to the one world editor, so
    // Edit's and Advanced's gizmos are one write path. Destroyed before the client it calls through.
    std::unique_ptr<ui::edit::GizmoSession> gizmoSession_;
    ui::session::ApiLevelCheck apiLevel_;
    // ---- the Studio shell (ADR-2293/2294): menus, bars, workspaces, palette, and the command registry they bind ----
    ui::shell::CommandRegistry commands_;
    ui::shell::StudioShell shell_;
    ui::shell::AboutDialog about_; // ADR-3415
    ui::shell::WhatsNewDialog whatsNew_; // ADR-3418
    std::string versionBefore_; // the version this person had before this one, or empty
    void noticeNewVersion();
    // ADR-3417 (application_updates.cpp): updates in the background.
    std::unique_ptr<updates::Updates> updates_;
    std::string appFolder_;                  // the .app this runs from, or empty
    std::string reopen_;                     // the project to open after Restart to Update
    double nextUpdateTick_ = 0.0;
    double othersLookedAt_ = 0.0;
    bool othersOpen_ = false;
    bool updatesHeldForShow_ = false;
    bool startCounts_ = false; // this start is still one that could turn out to have failed (going_back.hpp)
    double startedAt_ = 0.0;   // seconds it has run
    void initUpdates();
    void serviceUpdates();
    void restartToUpdate();
    // ADR-2360: the kit's one image and texture cache (Create's result thumbnails); reset before the device.
    std::unique_ptr<ui::kit::ImageCache> imageCache_;
    std::unique_ptr<ui::studio::HomeFiles> homeFiles_;         // Home's small pictures, in Studio's own folder
    std::unique_ptr<ui::kit::ImageCache> homeImageCache_;      // ... as textures, from the first time Home shows
    std::shared_ptr<ui::kit::GpuTexturePool> clipTextures_; // ADR-2730: the clip player's textures
    std::unique_ptr<ui::kit::ImageCache> viewerImageCache_; // C1: large slots for the result viewer's pictures
    // ADR-2278 (A2): the Create workspace; reset before the store and the control plane it points at.
    std::unique_ptr<platform::Pasteboard> pasteboard_; // ADR-3423: before create_, which reads it
    std::unique_ptr<ui::workspace::CreateWorkspace> create_;
    // ADR-2365..2368 (A3, D1): the Inspect workspace, on the operator's client. Reset before the client it calls through.
    std::unique_ptr<ui::inspect::InspectWorkspace> inspect_;
    std::unique_ptr<ui::draft::DraftControls> draft_; // 114 D2: the Draft switch, badge, popover and Render this view
    ui::draft::HeldFrame heldFrame_;                   // 114 D2 (U-11): the Draft view's held frame
    bool heldFrameWasHolding_ = false;
    std::uint64_t heldFrameViewVersion_ = 0;
    double draftLastPosition_ = 0.0;                   // the transport position last frame, for the scrub test
    void initInspectWorkspace();
    void initDraftControls();
    void serviceDraftControls();
    void runDraftDemo(const std::string& stage);
    std::uint64_t draftDemoLogged_ = 0;
    [[nodiscard]] bool holdSceneFrame(double renderTime);
    // ADR-3452: a piece of the world's preparation, when this frame has room for one. True: the world is on screen (or
    // about to be) and is not ready, so it is not drawn this frame.
    [[nodiscard]] bool serviceWorldPrepare(bool watched, bool suspended);
    // ADR-2398 (E-11): the Render workspace, on the operator's client. Reset before the client it calls through.
    std::unique_ptr<ui::workspace::RenderWorkspace> render_;
    [[nodiscard]] std::string allowPersonsFolder(const std::filesystem::path& folder);
    void initRenderWorkspace();
    // ADR-2416 (F-3): the Perform workspace: the controller is the only caller of setPerformanceMode, the port the
    // performer's controls write through (quiet during a show). Reset before the client the workspace calls through.
    std::unique_ptr<app::PerformController> performController_;
    std::unique_ptr<ui::studio::EnginePerformerPort> performerPort_;
    std::unique_ptr<ui::workspace::PerformWorkspace> perform_;
    double performFrameMs_ = 0.0, performGpuMs_ = -1.0, performCpuMs_ = 0.0;
    void initPerformWorkspace();
    // ADR-3364: when the pictures of the window the audience sees (the projection, else the editor) went up.
    PictureEvenness pictureEvenness_;
    PictureReport pictures_;
    platform::PresentTimes::Counts pictureCountsFrom_; // the window's counts when it became the one measured
    std::vector<double> shownTimes_; // the times that arrived this frame, for a live profile's own count
    double pictureTurnMs_ = 0.0, pictureRefreshMs_ = 0.0;
    void notePictures(double turnMs, double refreshHz);
    std::unique_ptr<ui::workspace::ShowSetupWorkspace> setup_; // ADR-2426 (F-8): the page before Perform
    void initShowSetup();
    [[nodiscard]] ui::workspace::SetupFacts showSetupFacts() const;
    [[nodiscard]] ui::studio::MonitorInputs performMonitorInputs();
    // ADR-3343: the live target's size while Perform is on screen.
    bool performDrawing_ = false;                // Perform drew its page this frame: the show is being drawn
    ui::studio::TargetSize performRoomPixels_;   // the room its live target is sized for
    // ADR-3343: a show is what the audience sees, so it is drawn with the film's camera and no gesture moves a camera.
    [[nodiscard]] bool showInProgress() const;
    // ADR-3353: once a frame, what the Mac is asked to hold: the screen saver off during a show, the system awake while
    // there is work, and "someone is here" while a MIDI device is played.
    void servicePower();
    std::unique_ptr<platform::PowerHost> powerHost_;
    std::unique_ptr<platform::PowerPolicy> power_; // releases into powerHost_, so it is declared after it
    bool stillsBusy_ = false;
    void serviceRenderCapture(); // --capture-ui-open render-start:<start>:<end>
    // The editing half of Inspect (its inspector, Problems, History, Timeline and Stems controls), on the same client.
    // Reset before the client it calls through.
    std::unique_ptr<ui::workspace::InspectEditor> edit_;
    void initInspectEditor();
    void openInInspect(const ui::edit::EditorTarget& target);
    void bindGestureArm(); // `--ui-script gesture`
    // ADR-2446 (F-11): `--ui-script golive`, the live sweep. One call per frame; the state is below.
    void bindGoLiveArm();
    void stepGoLiveSweep();
    [[nodiscard]] ui::studio::SweepFingerprint sweepFingerprint();
    struct GoLiveSweep {
        int stage = 0;
        std::uint64_t tick = 0;     // frames since the arm began
        std::uint64_t stageAt = 0;  // the tick the stage began
        std::vector<std::string> commands;
        std::size_t index = 0;
        std::string pending;        // the command asked, waiting to be judged
        ui::session::Gate gate;
        bool ran = false;
        ui::studio::SweepFingerprint before;
        ui::studio::SweepFingerprint baseline;
        ui::studio::SweepReport report;
        std::unique_ptr<api::Session> policy; // a session the engine's show policy covers
    };
    GoLiveSweep goLive_;
    // ADR-2520: `--ui-script c2demo|journey`, the acceptance demos (app/application_demo.cpp). The driver is a friend: its
    // phases read and press what a person would, through the workspaces' own actions and commands.
    friend class DemoDriver;
    void bindDemoArm();
    std::unique_ptr<DemoDriver> demo_;
    bool demoQuit_ = false; // the demo finished: leave the frame loop (no close prompt; the project is the run's)
    // A capture the demo asked for (`--capture-ui`'s path, any frame); empty when none is due.
    std::optional<std::filesystem::path> demoCapture_;
    // ADR-2690: the Studio E2E suite (`--e2e`), a friend for the same reason the demo is: it reads what the workspaces
    // read and feeds input through `handleInputEvent`.
    friend class e2e::Driver;
    void bindE2eArm();
    std::unique_ptr<e2e::Driver> e2e_;
    // Installs the test build's fake `claude` playing `--ai-script` on the control plane. False (logged) when it cannot.
    bool installScriptedClaude();
    // ADR-2446: the frame-time probe. `AVGEN_FRAME_TIME_PROBE=<label>[:<samples>]` records the host's frame interval after a
    // settling period and logs p50, p99 and missed frames once; `AVGEN_FRAME_TIME_GOLIVE=1` first turns the show on, so the
    // same project is measured with Perform showing and a show running. Never set outside a measurement.
    void serviceFrameTimeProbe(double frameIntervalMs);
    std::vector<double> probeFrames_;
    bool probeLogged_ = false;
    bool probeWentLive_ = false;
    // The viewport only looks around, never moving the film's camera: Inspect (the camera is set from its inspector,
    // not by dragging the canvas).
    [[nodiscard]] bool viewportKeepsFilm() const;
    // --capture-ui-open inspect-drag:<tab>, and `--ui-script gesture`: real property-row drags through the workspace's own
    // gesture, so the history shows one entry each.
    void serviceEditCapture();
    // Runs drags through the row gesture, one per call stage. Returns true while there is more to do.
    bool stepEditGestures(int drags, std::string& say);
    int editDemoStage_ = 0;
    int editDemoDrag_ = 0;
    std::uint64_t editDemoAt_ = 0;
    std::size_t editDemoBefore_ = 0;
    std::size_t editDemoNode_ = 0;
    std::string editDemoPath_;
    std::vector<float> editDemoBase_;
    int editDemoFrames_ = 0;
    std::string editDemoLook_; // inspect-drag:<tab>:<n>:<word>: a path word picking an Environment row, empty for a node
    std::vector<double> editDemoPressMs_; // mouse-down cost of each demo drag, milliseconds
    bool editDemoUndone_ = false;
    std::uint64_t seenRefusedWrites_ = 0; // C1: refused edits already announced
    [[nodiscard]] std::string playingStatusLine(); // ADR-3342
    std::string playingLineShown_; // what the status bar was last given
    std::uint64_t seenPlayedApart_ = 0;
    std::chrono::steady_clock::time_point playedApartAt_{};
    bool frameAllRequested_ = false; // Shift-F, or Inspect's "Frame all"
    // ADR-2368: what a capture asks Inspect to show (--capture-ui-open inspect:..., palette:...).
    void serviceInspectCapture();
    void runInspectDemo(int lastStage);
    void runNotesDemo(const std::string& which); // --capture-ui-open notes-demo:<viewport|list|result>
    int notesDemoStage_ = 0;
    std::uint64_t notesDemoAt_ = 0;
    int inspectDemoStage_ = 0;    // the next stage of the D1 demo
    bool inspectDemoWaiting_ = false;
    std::string inspectDemoAsset_;
    // C0.3: the project bar's usage meter, and when it was last read.
    ui::shell::UsageMeter usageMeter_;
    std::chrono::steady_clock::time_point usageReadAt_{};
    // ADR-2272, ADR-2275: the project experience (Home, the project sheets, banners, Overview) on the operator session.
    // Torn down before the operator's client it calls through.
    std::unique_ptr<ui::studio::ProjectController> projectUi_;
    // The bundled examples index (empty without an examples folder). Not offered in the interface: it tells the project
    // flows which files are examples, so a save over one asks first, and serves `--open-sequence example:`.
    std::vector<ExampleInfo> bundledExamples_;
    // Opens a lab's fixture with its overlay profile (`--open-sequence lab:`).
    std::function<void(const labs::LabDescriptor&)> openLab_;
    ui::studio::SurfaceState projectSurfaces_;
    std::uint64_t seenExport_ = 0; // ADR-3413: the last export whose end was told
    std::unique_ptr<ui::ControlPanel> panel_;

    // ---- viewport interaction (ADR-068) --------------------------------------------------------
    // Mouse gestures over the scene, and what the last click selected. The camera pose itself is
    // *not* stored here: it lives in the `camera/position` and `camera/target` parameters, which
    // already save, load, automate and route, and a copy beside them would be a second source of
    // truth for the same two vectors.
    // Where the editor put the world this frame (ADR-076). Everything that maps between the screen
    // and the scene reads it: how big to render, what aspect the camera has, and where a click
    // landed. Copied from the panel once per frame rather than read through it per event, so the
    // event handler does not reach into UI state and a scripted caller can run without a panel.
    // The main thread's own cost, phase by phase. Not GPU time and never reported as such: see
    // core/phase_profiler.hpp. Always collected -- a scope is two steady_clock reads and an add,
    // which measured below the clock's own resolution against an uninstrumented build -- so the
    // editor can show the distribution live and any run can be asked what it spent its frames on.
    core::PhaseProfiler cpuProfile_;
    UiScript uiScript_;

    ui::CanvasRect canvas_;
    // When the preview's view state was last written to the settings file (ADR-246). Throttled for
    // the same reason the editor layout is: a zoom combo dragged through its stops must not be a
    // file write per frame.
    double lastPreviewSave_ = 0.0;
    std::uint32_t renderWidth_ = 0;   // canvas size in framebuffer pixels; what the renderer is sized to
    std::uint32_t renderHeight_ = 0;
    std::uint32_t pendingWidth_ = 0;  // a canvas size waiting to settle before it is acted on
    std::uint32_t pendingHeight_ = 0;
    int pendingFrames_ = 0;
    // §15-§17: the editor's own render scale, chosen from the GPU frame time rather than from a
    // slider. It holds rung 0 (no reduction at all) unless the GPU is both over budget and the
    // thing the frame is waiting for. Live editor only -- `runHeadless` and `RenderJob` never
    // construct a decision, and the Offline tier pins `renderScale` to 1 regardless.
    InteractiveResolution autoResolution_;
    // ADR-3061: the proof that the GPU ran each live frame, and what the editor did about one it did not.
    std::unique_ptr<gpu::LiveFrameCheck> liveFrameCheck_;
    void serviceLiveFrameCheck();
    bool liveWorkStopped_ = false;       // ADR-3274: a piece of the last world frame did not run
    bool liveGpuFailureShown_ = false;   // the GPU-failure notice is raised once a run
    // ADR-3062: the rung the project being opened starts at, and the project the remembered rung is for.
    void startLiveQualityForProject();
    void rememberLiveRung();
    std::string liveRungProject_;
    std::size_t liveRungRemembered_ = ~std::size_t{0};
    std::size_t liveRungSeen_ = 0;
    int liveRungSettledFrames_ = 0;
    // ADR-3063: the world was drawn into nothing anyone could see (Overview, Home): frames skipped.
    std::uint64_t viewportFramesUnwatched_ = 0;
    std::chrono::steady_clock::time_point lastWorldFrameAt_{}; // ADR-364: the reduced-rate cadence's last drawn frame
    std::uint64_t worldFramesDrawn_ = 0; // frames the world was recorded in (the E2E reads it)
    bool viewportWasUnwatched_ = false;
    // ADR-3452. The preparation under way (null: none), the scene last drawn, and what the log says when it ends.
    std::shared_ptr<rendering::WorldPrep> worldPrep_;
    std::uint64_t worldDrawnIdentity_ = 0;
    struct WorldPrepRun {
        std::uint64_t identity = 0;
        int starts = 0; // a scene that changes every frame is drawn as it always was after a few
        int slices = 0;
        double spentMs = 0.0;
        double longestMs = 0.0;
        std::chrono::steady_clock::time_point began{};
    } worldPrepRun_;
    // ADR-1083: the ladder rung last applied to the renderer, and what it was applied under. A
    // change in any of them re-applies; nothing else touches the ladder's fields.
    struct AppliedLiveQuality {
        bool valid = false;
        std::size_t rung = 0;
        LiveQualityStrategy strategy = LiveQualityStrategy::Balanced;
        float scaleFloor = 1.0f;
    };
    AppliedLiveQuality appliedLiveQuality_;
    // The live tier's own settings (and any quality arm), captured once before the ladder first
    // touches them: what Ultra is, and what every rung's ceilings are ceilings on.
    rendering::QualitySettings liveQualityBase_;
    rendering::QualitySettings liveTierBase_; // ADR-1099: the tier before the profile and the project's ceilings
    std::uint64_t liveSettingsRevisionApplied_ = ~0ull;
    std::optional<QualityProfile> liveProfileApplied_;
    bool haveLiveQualityBase_ = false;
    // Smoothed for the Live panel's status line (an exponential average over about a second), so
    // the numbers can be read rather than watched flicker.
    double liveGpuMsShown_ = -1.0;
    double liveGpuSpanShown_ = -1.0;
    double liveIntervalShown_ = -1.0;
    double liveCpuMsShown_ = -1.0;
    // A Live panel warning latched with hysteresis: on after `hold` of `raise`, off after `hold` of `clear`.
    struct StickyWarning {
        bool on = false;
        std::chrono::steady_clock::time_point since{};
        bool update(bool raise, bool clear, std::chrono::steady_clock::time_point now,
                    std::chrono::steady_clock::duration hold = std::chrono::seconds(1)) {
            const bool toward = on ? clear : raise;
            if (!toward) {
                since = now;
            } else if (now - since >= hold) {
                on = !on;
                since = now;
            }
            return on;
        }
    };
    StickyWarning cpuWarning_;
    StickyWarning unsustainableWarning_;
    StickyWarning atBottomWarning_;
    std::uint64_t liveTransitions_ = 0;
    std::uint64_t liveTransitionsProfiled_ = 0;
    // ADR-1600: the drop reason. Pass medians at the level in force (reset on every move), the last drop's reason, and
    // a serial the live profile's trace uses to write it on the frame it happened.
    PassGrowthTracker livePassGrowth_;
    std::optional<LiveDropReason> lastLiveDrop_;
    std::uint64_t liveDropSerial_ = 0;

    ViewportGesture viewportGesture_ = ViewportGesture::None;
    // ADR-2750: Inspect's own movement. The arrow keys and Q/E fly the viewport (held keys, read each frame), and a
    // frame request glides there instead of jumping.
    std::uint8_t flyKeys_ = 0;
    float flySpeed_ = 0.0f; // metres per second; 0: chosen from the scene the first time it is needed
    CameraGlide viewportGlide_;
    std::chrono::steady_clock::time_point lastMotionTick_{};
    bool flyKeyEvent(const SDL_Event& event);      // true when the event was a fly key and is consumed
    bool viewportKeysLive() const;                  // the viewport is hovered or focused in Inspect
    void serviceViewportMotion();                   // once a frame: held fly keys, then any glide
    void glideViewportTo(const CameraPose& pose);
    // Inspect's 3D notes (ADR-2753): what is under a point of the picture, where a world point is on it, and the glide
    // that brings a place into view.
    [[nodiscard]] std::optional<ui::workspace::SceneHit> sceneHitAt(double u, double v);
    [[nodiscard]] std::optional<std::array<double, 2>> sceneProject(const std::array<double, 3>& world) const;
    void frameScenePlace(const std::array<double, 3>& world, const std::string& node);
    void frameSelectionNow(bool all);               // F, Shift+F, and a pick or outline click in Inspect
    float sceneRadius() const;
    glm::vec2 viewportLastMouse_{0.0f};
    glm::vec2 viewportDragTotal_{0.0f};   // how far this drag has travelled, to tell a click from a drag
    // Inspect's pointer (ADR-3169, ADR-3373). The left button looks around once it has travelled `kViewportDragThreshold`;
    // with Cmd held it is the notes' instead (no look, no pick); the right and middle buttons do nothing to the camera.
    bool viewportLookStarted_ = false;    // the left-drag has passed the threshold and is turning the camera
    bool viewportNoteGesture_ = false;    // a left press made with Cmd held: the notes' gesture, never a pick
    // A click asks a question about the frame that was on screen when it happened, so it is
    // answered after the next frame is drawn rather than inside the event handler, where the
    // identifier target still holds the previous frame and the camera may already have moved.
    bool viewportPickPending_ = false;
    glm::uvec2 viewportPickPixel_{0u};
    // The modifiers the click carried, held with it: the pick is answered a frame later and
    // SDL_GetModState by then is whatever the keyboard happens to be doing, not what was held down
    // when the button went up. Shift adds to the selection; alt reaches inside a group.
    bool viewportPickAdditive_ = false;
    bool viewportPickInsideGroup_ = false;
    // C1: this pick is a note asking which node is there. It never changes the selection; the answer goes to the notes.
    bool viewportPickForNote_ = false;
    glm::vec3 viewportPickPosition_{0.0f};
    bool viewportFreeModeAnnounced_ = false;

    // The armed placement tool (ADR-069). Empty asset id means the click selects instead of placing,
    // which is the default: a viewport that places something every time you click on it is a
    // viewport you cannot look around in.
    PlacementSettings placement_;
    std::string placementAssetId_;
    std::uint32_t placementSeed_ = 1u;

    // Places whatever the tool is armed with at a picked surface. Returns how many nodes it made.
    //
    // Superseded for interactive use by the world editor (ADR-092), which plans and commits inside
    // the UI pass against the CPU ground probe and so can show a ghost before the click. Kept
    // because it is the one entry point a scripted or headless caller can place through without a
    // pointer, and because `--ui-script`'s placement arm drives it.
    std::size_t placeAt(glm::vec3 position, glm::vec3 normal);
    // The editor's keyboard shortcuts (§43). Returns true when the key was the editor's, so the
    // application's own bindings do not also fire on it.
    bool handleEditorShortcut(const SDL_Event& event);
    // The transport's keys (ADR-102): space, home/end, the arrows and the loop toggle. Separate from
    // the editor's because they are allowed to repeat and because they mean the same thing whichever
    // panel has the focus.
    bool handleTransportShortcut(const SDL_Event& event);
    // One press of Left or Right: the playhead moves by the sequencer's current snap unit, or by the
    // next unit up with Shift (ADR-357). `direction` is -1 or +1.
    void nudgePlayhead(int direction, bool coarse);

    // Where the viewport is looking, and how a gesture moves it.
    //
    // **Both are mode-aware, and they are the only seam that needs to be** (ADR-391): every
    // navigation gesture in this editor -- a drag, the wheel, frame-selected, "go to camera" --
    // goes through this pair, so pointing them at the editor's own pose points all of them at it
    // at once. Under `ViewportCamera::Editor` they read and write `Composition::editorCamera`, and
    // `camera/*` is not touched at all; under `Film` they read and write `camera/position` and
    // `camera/target` exactly as they always have.
    [[nodiscard]] CameraPose viewportPose() const;
    void setViewportPose(const CameraPose& pose);
    // What the viewport is looking through *right now*, which is the user's choice narrowed by what
    // the canvas is currently for. Pushed onto the composition once per frame, before the update
    // that places the camera; see the definition for the two things that overrule the choice.
    [[nodiscard]] scene::ViewportView effectiveViewportView() const;
    void applyViewportView();
    // The user's choice. Editor by default -- navigating the view is not an edit to the film -- and
    // session state: it is never written to a project, which is what makes a render immune to it.
    scene::ViewportView viewportView_{scene::ViewportCamera::Editor, scene::kNoCamera};
    // The world is not drawn while a speed measurement runs (app/profile_pause.hpp).
    std::shared_ptr<ProfilePause> profilePause_ = std::make_shared<ProfilePause>();
    bool profilePaused_ = false;
    bool profileCameraMoved_ = false;
    bool profilePausedBefore_ = false;
    scene::ViewportView profileView_; // the viewpoint chosen when the run began
    std::uint64_t profilePictures_ = 0; // measured runs already answered with a picture
    // Puts the camera in free mode, because position and target are ignored in orbit mode and a
    // gesture that silently moves nothing is indistinguishable from a dead input.
    // `deliberate` is whether the user asked for the camera in words rather than by moving the
    // mouse. Only a deliberate gesture may stand the director down while the camera is locked; see
    // `ui::viewportMayReleaseDirector` for what that protects and why it is not a preference.
    //
    // ADR-391: **no longer on the path of an ordinary drag.** It returns at once unless the frame
    // on screen is the film's, which is the only case where moving the view is an edit to it.
    void ensureFreeCamera(bool deliberate = false);
    // G-9: the film's camera is always protected from an incidental gesture (there is no toggle); only a deliberate
    // request -- Camera > Disable Auto-director -- stands the director down.
    // G-9: Camera > Discard Director's Cut... asked; the confirmation is drawn until it is answered.
    bool askDiscardCut_ = false;
    void drawCameraModals();
    bool cameraLockAnnounced_ = false; // the log line is once a session, not once a frame
    // One raw SDL event on its way to ImGui, the viewport and the shortcut table.
    void handleInputEvent(const SDL_Event& event);
    void handleViewportEvent(const SDL_Event& event);
    // Scripted mouse input for checking the viewport end to end; see the definition.
    void runViewportProbe(int frameIndex);
    void serviceViewportPick();
    // Cuts the camera to the loaded track. Main thread; mutates the timeline.
    Result<void> directCameraFromTrack();
    // ADR-064/066: one job system for the application, and the world builder that submits to it.
    // Declared after the panel so they outlive it during teardown -- the panel holds raw pointers
    // to both, and a job finishing while the panel is being destroyed would otherwise be a race.
    std::unique_ptr<JobSystem> jobs_;
    std::unique_ptr<WorldBuilder> worldBuilder_;
    std::unique_ptr<Engine> engine_;
    ContactSoundPreview contactSounds_; // ADR-3241: beside the song, in the window
    FileWatcher engineShaderWatcher_{0.5};

    // ---- the AI control plane (ADR-094) ---------------------------------------------------------
    // Optional in the strongest sense: null in a headless run, and with no provider configured the
    // rest of the application behaves exactly as it did. The frame loop's only obligation to it is
    // `pump()`, which runs queued tool bodies on this thread under a time budget -- everything
    // else happens on a job worker. Reset first in the destructor, because it cancels the running
    // task and waits for it, and the panel holds a raw pointer to it.
    std::unique_ptr<ai::ControlPlane> ai_;
    // --ai-script's throwaway Claude config folder: kept for the whole process (a later iteration resumes its
    // transcripts), removed in ~Application after ai_.
    std::filesystem::path aiScriptConfigDir_;
    bool liveControlAllowed_ = false; // ADR-2133's decision, recorded in the operator session's permissions (ADR-2320)
    AppSettings settings_;
    std::filesystem::path settingsPath_;
    void saveSettings();
    // ADR-2298: the Claude accounts (Settings > Assistant and the project bar's menu). After `settings_`, whose `claude`
    // section it edits, so it goes first; its destructor ends any child it started. Null in a headless run.
    std::unique_ptr<claude::ClaudeAccounts> claudeAccounts_;
    // ADR-3400: the person's Antigravity CLI, and which assistant they chose. After `settings_` for the same reason.
    std::unique_ptr<gemini::GeminiAccount> gemini_;
    std::optional<std::string> installerAnswer_; // read once
    [[nodiscard]] std::optional<ai::AssistantKind> chosenAssistant(); // empty: the person is asked
    std::string chooseAssistant(ai::AssistantKind kind);              // "" when it is the one in use now, else why not
    void applyGeminiSettings();
    std::unique_ptr<TakeControl> takes_; // made on first use
    std::uint64_t shellFrames_ = 0; // frames the Studio shell has drawn (for --capture-ui-open's timing)
    void serviceClaudeAccounts();
    // ADR-1705: the MIDI rig's file (`<preferences>/midi-rig.json`; empty in a headless run: no rig) and the hub's rig
    // revision it last saved. serviceLiveScenes saves the rig when the hub's revision moves on.
    std::filesystem::path midiRigPath_;
    bool liveOscAfterLoad_ = false; // ADR-2133: whether this run listens for OSC (liveControlFor)
    std::uint64_t midiRigSaved_ = 0;
    std::chrono::steady_clock::time_point midiRigSavedAt_{};
    void saveMidiRig(bool force);
    // ADR-1521: opens a capture device with its remembered channel map (or --input-sources); `synthetic:<n>` is the
    // benchmark generator. And the id a device is remembered by, from an id, a name or a name substring.
    Result<void> openAudioInput(const std::string& selector);
    [[nodiscard]] static std::string inputDeviceId(const std::string& selector);
    // The per-instance LOD rung behind `DebugViewOptions::lod`, read from the cull pass's own
    // `lodIndex` buffer. Empty unless the overlay is on: it is a blocking readback per scattered
    // object and it belongs to the frame owner to decide when that is worth paying for.
    void initControlPlane(api::SessionOptions session);
    // U-20: points the control plane at Claude Code and the active account from `settings_.claude`.
    void applyClaudeSettings();
    // ADR-2268: the operator session, its client, poller, job feed and the shared store. `readRoots`: what it may read.
    void initOperatorSession(const std::vector<std::filesystem::path>& readRoots);
    // Once a frame, after the host queue is pumped: deliver results, poll session.info, refresh the jobs, the store.
    void serviceOperatorSession();
    // The save after a Create request: when the request that was running ends, and the project has a file and unsaved
    // changes, Studio saves it (ProjectController::autosave). Never while a request is running.
    void serviceIterationAutosave();
    // ADR-3351: saving by itself. Only in a window a person is using; a scripted, measured or headless run never writes
    // unless a test sets `autosaveInScripted_`.
    void serviceAutosave();
    // ADR-3385: the automatic clean-up of the project's old files. Only in a window a person is using, or while
    // a test sets `cleanupQuietForTest_`.
    void serviceCleanup();
    [[nodiscard]] std::string workInProject() const;
    // ADR-3414: goes on with the open project in its new place, with everything of this run that knows where it was.
    [[nodiscard]] ui::studio::ProjectHooks::Followed followProject();
    void restoreVersion(const std::string& name);
    std::unique_ptr<Autosaver> autosaver_;
    std::unique_ptr<cleanup::CleanupHost> cleanup_;
    std::optional<double> cleanupQuietForTest_;
    std::vector<std::filesystem::path> autosaveAppContent_; // projects under these are examples: copies only
    bool autosaveInScripted_ = false;
    double autosaveSecondsForTest_ = 0.0; // 0: the settings' minutes
    bool requestSavePending_ = false; // the save ADR-3158 makes is about to be written
    bool neverSavedOffered_ = false;
    double lastInputSeconds_ = 0.0; // autosave waits for a quiet moment
    std::shared_ptr<ai::AgentTask> autosaveHandled_; // the last request whose end was seen
    bool autosaveSeen_ = false;
    bool autosavePending_ = false; // a request ended: save once the project can
    // ADR-2294: registers Studio's commands and binds the shell's own (workspaces, Go to Anything, notifications).
    void initStudioShell();
    // The shell's frame: its host facts from this frame.
    void drawStudioShell(const ::avgen::ui::FrameStats& stats);
    // What the shell reads and calls this frame.
    [[nodiscard]] ui::shell::ShellHost shellHost();
    // ADR-2272: the project experience, once the operator session and the examples exist; drawn in the UI frame.
    void initProjectExperience();
    void drawProjectExperience();
    void serviceHomeFiles();
    [[nodiscard]] ui::studio::SurfaceHost projectSurfaceHost();
    // ADR-1562: one frame of the startup "compiling shaders" screen (the pipeline wait hook).
    // ADR-3454: the start, behind the splash main() put up (null: none). The window is concealed until Studio, and a
    // double-clicked project, have been drawn.
    void serviceStartWait(const gpu::PipelineCompileProgress& progress);
    void serviceStartReveal();
    StartSplash* startSplash_ = nullptr;
    int startSettledFrames_ = 0;
    std::chrono::steady_clock::time_point startDrawing_{};
    bool bootQuitRequested_ = false;
    // Runs `--ai-prompt` / `--ai-script` to completion on this thread, servicing the control
    // plane's queue the way the frame loop would. Returns a process exit code.
    int runAiTask();
    // The frame numbers the performance tool reports, copied once per frame from the same values
    // the status bar shows. Plain doubles rather than a `ui::FrameStats`, so this header does not
    // have to pull the UI layer in for four numbers.
    double lastCpuFrameMs_ = 0.0;
    double lastFrameIntervalMs_ = 0.0;
    double lastFps_ = 0.0;
    double lastGpuFrameMs_ = -1.0;
    std::uint64_t lastTransportDiscontinuity_ = 0;
    // The shot the director cut, so starring an object re-cuts it (see `refreshDirection`).
    DirectorState cameraDirection_;
    // The Auto-director's controls have two homes and neither can be told when the other moves: the
    // panel edits `cameraDirection_.settings` in place, and `Engine::autoDirector()` is the copy
    // `saveProject` writes and `loadProject` replaces. One function reconciles them once a frame,
    // which is why no load site has to remember to -- a project opened from the command line, from
    // the menu or by a file drop all arrive the same way, as the engine's copy no longer matching
    // what was last seen.
    void syncDirectorSettings();
    AutoDirectorSettings lastDirectorSync_;
};

} // namespace avgen::app
