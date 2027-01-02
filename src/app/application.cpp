#include "app/project_package.hpp"
#include "app/song_providers.hpp"
#include "gpu/work_slicer.hpp"
#include "app/live_audio_policy.hpp"
#include "ui/warning_words.hpp"
#include "ui/frame_graph.hpp"
#include "ui/midi_input_setting.hpp"
#include "ui/midi_clock_setting.hpp"
#include "ui/studio/playing_line.hpp"
#include "ui/edit/pointer_editor.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/studio/hands.hpp"
#include "ui/studio/perform_target.hpp"
#include "audio/synthetic_capture.hpp"
#include "app/application.hpp"
#include "app/startup.hpp"
#include "app/world_prepare.hpp"

#include "app/take_control.hpp"
#include "app/take_playback.hpp"
#include "platform/microphone.hpp"
#include "platform/trash.hpp"
#include "take/take_reader.hpp"
#include "app/demo_driver.hpp" // ADR-2520: ~Application destroys the demo driver
#include "app/e2e/studio_e2e.hpp" // ADR-2690: and the E2E driver
#include "ai/file_access.hpp"
#include "ai/studio_plugin.hpp"
#include "app/offline_render.hpp"
#include "api/version.hpp"
#include "ui/kit/image_cache_gpu.hpp"
#include "ui/shell/command_table.hpp"
#include "ui/shell/keys.hpp"
#include "ui/workspace/create_claude.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/text_flow.hpp"
#include "ui/kit/tokens.hpp"
#include "control/midi_rig.hpp"
#include "control/osc.hpp"

#include "gpu/pipeline_compile.hpp"
#include "rendering/procedural_renderer.hpp" // ADR-1493: compiledMaterialsActive
#include "core/process_memory.hpp"
#include "footage/reader.hpp"
#include "core/json_file.hpp"
#include "app/live_profile_session.hpp"
#include "app/cli_batch.hpp"
#include "app/directing_evaluate.hpp"
#include "app/live_profile_hook.hpp"
#include "app/directing_plan_file.hpp"
#include "labs/overlays.hpp"


#include "app/camera_director.hpp"
#include "app/world_director.hpp"
#include "app/examples.hpp"
#include "app/open_history.hpp"
#include "app/project_users.hpp"
#include "assets/video_writer.hpp"

#include <spawn.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
#include <sys/wait.h>
#include <nlohmann/json.hpp>

#include <cstdio>
#include <fstream>
#include <fmt/ranges.h>

#include "assets/image.hpp"
#include "rendering/shader_layer.hpp"
#include "rendering/shader_probe.hpp"
#include "core/rng.hpp"
#include "scene/procedural.hpp"
#include "core/time.hpp"
#include "core/build_info.hpp"
#include <cstdlib>

#include "core/interaction_latency.hpp"
#include "core/phase2_probe.hpp" // TEMPORARY: ui-responsiveness phase 2
#include "gpu/context.hpp"
#include "gpu/blank_frame.hpp"
#include "gpu/readback.hpp"
#include "gpu/surface.hpp"
#include "gpu/shader_library.hpp"
#include "assets/texture_cache_store.hpp"
#include "platform/opening_layer.hpp"
#include "platform/system_quit.hpp"
#include "platform/window.hpp"
#include "rendering/environment.hpp"
#include "rendering/particle_renderer.hpp" // ADR-360: kMaxWarmUpFrames, the --particle-warmup cap
#include "rendering/scene_renderer.hpp"
#include "rendering/debug_visualizer.hpp"
#include "app/world_builder.hpp"
#include "app/director_stills.hpp"
#include "app/updates/going_back.hpp"
#include "ui/control_panel.hpp"

#include <imgui.h>
#include <imgui_internal.h>
#include "ui/imgui_layer.hpp"
#include "ui/ui_logic.hpp"
#include "ui/unsaved_changes.hpp"

#include <SDL3/SDL.h>

extern char** environ; // NOLINT(readability-redundant-declaration): ADR-2298, the Claude accounts' children
#include <glm/gtx/quaternion.hpp>
#include <imgui.h>

#ifdef __APPLE__
#include <libproc.h>
#include <mach/mach_time.h>
#endif
#include <unistd.h> // getpid, for the per-process benchmark session id

#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <functional>
#include <numbers>
#include <sstream>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace avgen::app {

// ADR-320: the side of the one texture the Render panel's frame preview is uploaded into. 512
// rather than a number per render, because `RenderJob::kPreviewMaxDimension` is 480 and every
// output shape's downscale therefore fits in one corner of this whatever the aspect ratio -- so
// the texture is created once and never replaced, and ImGui caches exactly one bind group for it.
constexpr std::uint32_t kRenderPreviewAtlas = 512;

namespace {
// Shows `file` in Finder with the file selected (macOS `open -R`), or the folder it would be in.
void revealFile(const std::filesystem::path& file) {
    const package::Reveal reveal = package::revealOf(file);
#ifdef __APPLE__
    if (reveal.select) {
        const std::string path = reveal.item.string();
        char* const argv[] = {const_cast<char*>("open"), const_cast<char*>("-R"), const_cast<char*>(path.c_str()), nullptr};
        pid_t pid = 0;
        if (posix_spawn(&pid, "/usr/bin/open", nullptr, nullptr, argv, environ) == 0) {
            int status = 0;
            (void)waitpid(pid, &status, 0);
            return;
        }
    }
#endif
    (void)SDL_OpenURL(("file://" + (reveal.select ? reveal.item.parent_path() : reveal.item).string()).c_str());
}
// "a:b:c" -> {"a","b","c"}. Empty tokens are dropped so a trailing separator is not an arm.
std::vector<std::string> splitList(std::string_view spec, char sep) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= spec.size()) {
        const std::size_t at = spec.find(sep, start);
        const std::string_view token =
            spec.substr(start, at == std::string_view::npos ? std::string_view::npos : at - start);
        if (!token.empty()) {
            out.emplace_back(token);
        }
        if (at == std::string_view::npos) {
            break;
        }
        start = at + 1;
    }
    return out;
}

// An arm's name may carry "+"-separated flags after the script, each meaning "run this block with
// one of ADR-233's fixes put back". That is what makes a before/after a *difference* rather than a
// comparison of two runs on a machine three agents share: the two arms are blocks of the same
// process, seconds apart, under the same contention and the same thermal state.
//
//   idle+legacy     the procedural double generation, restored
//   sliders+skynow  the sky IBL rebuilt inside the frame again, undeferred
//   strip+seeknow   the playhead's re-simulation back inside the gesture, undeferred
struct UiAbArm {
    std::string script;
    bool legacyProcGen = false;
    bool eagerSky = false;
    bool eagerSeek = false;
};
UiAbArm parseUiAbArm(std::string_view spec) {
    UiAbArm out;
    std::size_t start = 0;
    bool first = true;
    while (start <= spec.size()) {
        const std::size_t at = spec.find('+', start);
        const std::string_view token =
            spec.substr(start, at == std::string_view::npos ? std::string_view::npos : at - start);
        if (first) {
            out.script = std::string(token);
            first = false;
        } else if (token == "legacy") {
            out.legacyProcGen = true;
        } else if (token == "skynow") {
            out.eagerSky = true;
        } else if (token == "seeknow") {
            out.eagerSeek = true;
        } else {
            // An unknown flag must not read as "no flag": it would silently measure the arm twice
            // and report the pair as a null result (ADR-182's vacuous arm, exactly).
            out.script = "?" + std::string(token);
        }
        if (at == std::string_view::npos) {
            break;
        }
        start = at + 1;
    }
    return out;
}

} // namespace

std::string usageText() {
    return "usage: avgen [options]\n"
           "  --audio <file>      load an audio file at start-up\n"
           "  --scene <file>      load a glTF/GLB scene (default: built-in orb)\n"
           "  --env <file>        load an equirectangular .hdr environment map\n"
           "  --composition <f>   load a scene composition file (avgen-scene JSON)\n"
           "  --export-project <Name.avgen>  with --project: a copy of the project for sharing, with every\n"
           "                      file it uses and nothing that was only the work on it. Never replaces\n"
           "                      anything. Headless, no GPU\n"
           "  --with-sources      with --export-project: also the Blender and Houdini source files\n"
           "  --with-videos       with --export-project: also the finished videos in renders/\n"
           "  --with-recordings   with --export-project: also the live recordings\n"
           "  --render <out>      offline render (headless) to a PNG sequence directory or a video file\n"
           "  --pathtrace <out.exr>  CPU path trace (headless, no GPU) of one frame to scene-linear EXR;\n"
           "                      takes its resolution from --size\n"
           "  --hybrid <out>      hybrid render: opaque surfaces path-traced on the CPU, everything\n"
           "                      else (sky, water, glass, particles, clouds, fog, post) by the raster around\n"
           "                      them; --render's outputs, one frame at --pt-seconds or a --range; the GPU\n"
           "                      lock is held only for the raster\n"
           "  --pt-samples <n>    samples per pixel for --pathtrace (default 32)\n"
           "  --pt-depth <n>      path depth for --pathtrace (default 4)\n"
           "  --pt-seconds <s>    timeline second to trace (default 0)\n"
           "  --pt-seed <n>       sampler seed; the image is a pure function of it\n"
           "  --pt-threads <n>    worker threads (0 = hardware concurrency)\n"
           "  --pt-aovs           write one multi-layer EXR with albedo, normal, emission, depth, id\n"
           "  --pt-denoise        denoise with OIDN (needs a build with the denoiser; --hybrid does by\n"
           "                      default when the build has it and the project's pathtrace block\n"
           "                      does not say)\n"
           "  --no-pt-denoise     do not denoise (a raw --hybrid in a build with the denoiser)\n"
           "  --resume            --render or --hybrid to a png/exr sequence: skip the frames already in the\n"
           "                      folder and start at the first missing one, numbered as in the whole\n"
           "                      range (a stopped long render goes on where it stopped)\n"
           "  --no-supervise      with a sequence render, do not re-run on a GPU failure\n"
           "  --pt-probe          report directional albedo above 1; does not alter the image\n"
           "  --pt-rebuild-bvh    rebuild the whole BVH every frame of a traced range instead of only\n"
           "                      what changed; does not alter the image\n"
           "                      (.mov/.mp4/...); size/fps/range/codec from the project's render settings\n"
           "  --format <kind>     render output kind: png (default for a directory), exr (scene-linear half\n"
           "                      EXR sequence, before tone mapping), or video\n"
           "  --range <a>:<b>     render time range in seconds (either side may be empty); with\n"
           "                      --headless and no --render, every benchmark block starts at <a>\n"
           "  --camera <name>     look through this authored camera for the whole run (render, headless,\n"
           "                      --lab-case, --live-profile), whatever the director does; by display name\n"
           "                      or slug. An unknown name is an error that lists the cameras\n"
           "  --camera-pose <ex,ey,ez,ax,ay,az[,fov]>  look from a fixed eye at a fixed aim instead\n"
           "  --codec <id>        video codec: prores4444, prores422, h264, hevc, or an ffmpeg encoder name\n"
           "  --quality <0-100>   video quality\n"
           "  --queue <file>      run a render queue (JSON list of projects and render settings), headless\n"
           "  --input [name]      analyze a live capture device (substring of its name; default device)\n"
           "  --live              turn live Sonic input on: MIDI notes and the audio input drive the Sonic\n"
           "                      Character and musical context.\n"
           "                      Perform shows what arrives; Show setup picks the audio and MIDI devices\n"
           "  --start-projection  press Start projection in Show setup once the editor is up\n"
           "  --midi <filter>     MIDI sources to listen to for this run: a name substring, or * for all.\n"
           "                      The editor opens MIDI input itself; any other run only with this flag\n"
           "  --sonic-live-log <f>  with live Sonic input: one CSV row per frame (host times, sonic.*,\n"
           "                      timbre.*, notes.*, visual.*) for latency and response measurements\n"
           "  --live-sky-rate <hz>  editor: the procedural sky's lighting rebuilds a second, at most, its\n"
           "                      background drawn from the current sky every frame (default 2,\n"
           "                      0 = the background from the lighting cube)\n"
           "  --live-capture <d>  with live Sonic input: every 2nd frame (--live-capture-every <n>) re-rendered\n"
           "                      at 960x540 (--live-capture-size WxH) into <d> as PPM plus frames.csv, for a\n"
           "                      review clip; costs frame time\n"
           "  --osc-port <n>      OSC listen port (overrides the project's control map). The editor listens\n"
           "                      on 127.0.0.1:9000 by default; any other run (headless, render, capture,\n"
           "                      --ai-script) opens no OSC listener unless --osc-port or --osc-bind is given\n"
           "  --osc-bind <addr>   the interface OSC listens on (default 127.0.0.1, this machine only).\n"
           "                      0.0.0.0 = every interface: anyone on the network can then set any\n"
           "                      parameter (no authentication); a warning is logged\n"
           "  --no-osc            open no OSC listener, even in the editor\n"
           "  --drop-pinned-overrides  with --project and --save-project: leave out the parameter values\n"
           "                      that only repeat the scene's own value (what an older save wrote), so\n"
           "                      scene-file edits reach them again\n"
           "  --list-audio-devices, --list-midi   enumerate inputs and exit (audio: id, channels per\n"
           "                      Core Audio stream, rate)\n"
           "  --input-sources <n>  analyze channels 1..n of the --input device as stem.in<c>.*; overrides\n"
           "                      the saved channel map; or named: <key>@<channel>[:<role>],... (role drums, bass,\n"
           "                      synth, vocal, other; e.g. drums@2:drums: channel 2 as stem.drums.*)\n"
           "  --input-meter <device> [s]  every input channel's peak once a second for s seconds (default\n"
           "                      20), through the multichannel capture path; device = id or name\n"
           "  --version           engine version, API level and build revision, then exit (no GPU)\n"
           "  --describe <what> [--out <dir>]  the published contracts as JSON: tools, errors,\n"
           "                      schema:project, schema:scene, features, version, baseline or all;\n"
           "                      --out writes schemas/ and docs/api/ under <dir> (no GPU)\n"
           "  --labs                              the Engineering Lab Suite: what each lab owns,\n"
           "                                      what it does not, and where its decision is made\n"
           "  --lab-case <lab>:<n>                open a lab case: its fixture, second, size, tier,\n"
           "                                      arms and overlays (docs/engineering-labs.md)\n"
           "  --output <d>[:fullscreen|:WxH]      add an output window on display index <d> (repeatable)\n"
           "  --example <name>    open a built-in example by name (see examples/index.json)\n"
           "  --syphon <name>     publish the frame as a Syphon server (macOS)\n"
           "  --ndi <name>        publish the frame as an NDI source (needs the NDI runtime installed)\n"
           "  --shader <file>     add a user shader layer behind the scene (repeatable)\n"
           "  --post <file>       add a user shader layer as a post effect (repeatable)\n"
           "  --project <file>    load a project (parameters, routes, sources, presets, shaders) at start-up\n"
           "  --sonic-trace <f>   with --project: write the Sonic Garden signals (sonic.*, notes.*, timbre.*, response.*,\n"
           "                      visual.*, beat.*, music.*, stem.*, role.*, env.*, macro.*, signal.*) per frame as\n"
           "                      CSV, and a summary; no GPU\n"
           "  --trace-finals      with --sonic-trace: also every route target's final value, one column per\n"
           "                      parameter component (\"final:<path>[<c>]\"), so two projects' routing can be compared\n"
           "                      frame by frame; with --sonic-live-log, the same columns live\n"
           "  --audit-routes <f>  with --project: write every route, timeline track, effect default\n"
           "                      route and effect with a verdict (live / dead / hazard) and the\n"
           "                      reason to <f> as JSON (\"-\" = stdout), and exit. Headless, no GPU;\n"
           "                      --fps overrides the frame rate the event rules sample at\n"
           "  --validate-space <scene|project> [--json f] [--text f] [--rules f] [--margin m] [--strict]\n"
           "                      as the FIRST argument: the room / spatial validator.\n"
           "                      Headless, no GPU; prints the report and exits\n"
           "  --propose-reactivity <f>  with --project: write the Director's default audio-reactivity\n"
           "                      proposal (routes at three levels with the reason for each, their\n"
           "                      liveness verdicts and the JSON to install them) to <f> (\"-\" = stdout),\n"
           "                      and exit. Headless, no GPU; the project file is not changed\n"
           "  --generate <file>   compose a world from a recipe (see examples/recipes/) at start-up\n"
           "  --direct            cut the camera to the loaded track: folds the audio into\n"
           "                      musical sections and shoots the world's heroes\n"
           "  --director <k=v,..> --direct with the Auto-director panel's settings:\n"
           "                      mode=continuous|edited|song, autonomy=locked|guided|expressive,\n"
           "                      minShot, minBuildShot, maxShot (s), maxSpeed (m/s),\n"
           "                      maxSwing (deg/s), dwell (shots), seed\n"
           "  --song-plan <file>  load a song plan (sections and shot intents) for mode=song; for\n"
           "                      this run it is cut instead of the project's own sections\n"
           "  --cut-report <f>    after a mode=song --direct, write the cut as JSON: every shot's span,\n"
           "                      subject, arc and the reason for its duration\n"
           "  --plan <file>       compile a Director Plan (shots, cues, set pieces) into the project and\n"
           "                      install it, before any --director cut; exits non-zero when an item\n"
           "                      could not be built\n"
           "  --plan-report <f>   write what --plan did as JSON: findings, blocked items, each set\n"
           "                      piece's scenario and nominal moments\n"
           "  --critic <path>     the Creative Critic's CLI, for the Director's director.evaluate\n"
           "                      (default $AVGEN_CRITIC)\n"
           "  --critic-url <url>  where that Critic listens (default $AVGEN_CRITIC_URL, else the CLI's)\n"
           "  --save-project <f>  write the project on exit\n"
           "  --save-scene <f>    write the scene on exit (the camera collection and its shot\n"
           "                      track live here, not in the project)\n"
           "  --play              start playback immediately (a project otherwise opens stopped)\n"
           "  --start-at <s>      live editor: put the playhead at second s before the first\n"
           "                      frame, so a --profile-cpu or --ui-ab run measures that shot\n"
           "                      (a diagnostic; headless runs use --range)\n"
           "  --frames <n>        exit after n frames\n"
           "  --stress <seed>     apply random slider-like actions every frame (seek, params, routes, volume)\n"
           "  --ai-prompt <text>  run one AI task at start-up with Claude Code, on the signed-in account\n"
           "  --ai-script <file>  run the AI control plane against the test build's fake claude, which\n"
           "                      plays a script (JSON with a 'turns' array). Deterministic: no account,\n"
           "                      no network, real tools\n"
           "  --ui-script <arms>  drive the editor with a repeatable interaction: comma-separated from\n"
           "                      hover,sliders,panels,select,scrub,camera,tabs,edit,strip,gizmo,box,\n"
           "                      star,click,drag,gesture (Inspect: property-row drags, one history entry\n"
           "                      each; --workspace inspect; writes the project, so not in all)\n"
           "                      -- or idle, or all. The acceptance demos, never in all: c2demo\n"
           "                      (the C2 multi-agent demo on --project, in Create) and journey (J1\n"
           "                      from Home); each logs one PASS/FAIL/SKIP line per step, captures\n"
           "                      each step, and exits non-zero on a failure (tools/demo/run-demo.sh)\n"
           "  --demo-out <dir>    where c2demo/journey write captures and the summary (AVGEN_DEMO_OUT)\n"
           "  --e2e <filter>      run the Studio E2E suite: all, smoke, a category, a test id or a tag\n"
           "                      (comma list); tools/studio-e2e/run.sh is the way to run it\n"
           "  --e2e-out <dir>     where --e2e writes report.md, report.json, captures and scratch\n"
           "  --ui-ab <a>:<b>..   interleave those --ui-script arms in blocks inside ONE process and\n"
           "                      report each arm's frame distribution side by side. The only honest\n"
           "                      way to compare two interactions on a machine other agents share\n"
           "  --ui-ab-frames <n>  frames per block (default 120; keep it a multiple of 60, the\n"
           "                      pointer arms' gesture cycle)\n"
           "  --ui-ab-blocks <n>  passes over the arm list (default 4)\n"
           "  --ui-ab-settle <n>  frames discarded after each switch (default 12)\n"
           "                      an arm may be suffixed '+legacy' (procedural double-generation\n"
           "                      restored), '+skynow' (sky IBL rebuilt inside the frame) and/or\n"
           "                      '+seeknow' (the playhead's re-simulation back inside the gesture),\n"
           "                      so each fix has a before arm in the same process\n"
           "  --canvas-scale <f>  render the world at this fraction of the canvas's pixels (0.25-1)\n"
           "  --canvas-size <w>x<h>  pin the editor canvas's render target to exactly these pixels (for\n"
           "                      measurement); the picture is letterboxed into the canvas. Opens on the main display\n"
           "  --parked-clock <ambient|frozen>  the editor's world clock while the transport is parked:\n"
           "                      ambient (default) keeps the world moving on the wall clock; frozen\n"
           "                      holds it, so a parked frame costs a static one. Never a render\n"
           "  --adaptive-scale <on|off>  on: the live quality ladder holds the target frame rate;\n"
           "                      off: Ultra, always. Overrides the settings file for this run; never\n"
           "                      applies to a render, where the Offline tier is pinned\n"
           "  --live-quality <auto|ultra|high|medium|low|emergency>  the same, naming the level to pin (the\n"
           "                      rung in Perform's monitor, and in Show setup > Quality)\n"
           "  --live-target <fps>  the live frame-rate target; the GPU budget is derived from it with\n"
           "                      12% headroom (default: the setting, 60)\n"
           "  --live-frame-cap <on|off>  pace the live editor's frames at the target (a whole number of\n"
           "                      vsyncs) (default: the setting, on)\n"
           "  --live-vsync-align <on|off|ms>  with the cap, slew its phase so a frame's GPU ends just before a\n"
           "                      vsync, as early as the display turns out to need; a number is a fixed\n"
           "                      extra room instead (default on)\n"
           "  --live-late-latch <on|off>  with live input, build the editor UI before the engine update so the\n"
           "                      audio is read as late as possible in the frame (default on)\n"
           "  --adaptive-floor <s>  the lowest scale the ladder may reach, 0.38-1\n"
           "  --live-aa <fxaa|off>  the live viewport's edge antialiasing (default: the setting, fxaa);\n"
           "                      given, it also applies to a headless playback run\n"
           "  --supersample <f>   offline render only: render the scene at this multiple of the output\n"
           "                      (1 to 2; 1 turns off what the project asks for)\n"
           "  --sim-checkpoint-mb <n>  memory simulated grids may hold in GPU checkpoints for an exact\n"
           "                      seek (default 512, 0 = none: every seek replays from 0)\n"
           "  --particle-warmup <n>  step the particle pools n frames before the first frame of a\n"
           "                      render range or after a seek, so the range does not open on an\n"
           "                      empty field. 0 (the default) is the bloom-in. Use at\n"
           "                      least the scene's longest particle lifetime, in frames; capped\n"
           "                      at 240\n"
           "  --no-pre-roll       a render of a range that starts after 0: skip the pre-roll that gives\n"
           "                      its first frames the history a render from 0 has (the particles\n"
           "                      alive at the start, motion blur's last frame). A quick preview only:\n"
           "                      the frames are not the film's, and the render says so\n"
           "  --viewport-matches-render   lift the distance detail limits in the viewport too, so\n"
           "                      live playback shows what a render will (costs frame time)\n"
           "  --preview-mode <m>  open the canvas in workspace | outputFrame | outputPreview. The\n"
           "                      last two render at the project's output aspect ratio\n"
           "  --aov <list>        offline render only: write auxiliary passes beside the frames as\n"
           "                      scene-linear EXRs. normal (xyz + roughness in alpha), emission,\n"
           "                      depth (meters), velocity, id, shadow (directional visibility of\n"
           "                      lights 0/1/2, recomputed at full resolution; refused\n"
           "                      on a scene with no directional light). Comma separated.\n"
           "  --post-stages <dir> offline render only: write every intermediate the post chain\n"
           "                      rendered -- exposure, bloom/prefilter, bloom/downN, bloom/upN,\n"
           "                      halation/*, wide, composite, fxaa, sharpen -- as scene-linear\n"
           "                      EXRs at the resolution the chain chose, plus stages.json with\n"
           "                      each one's extent, peak and mean. A diagnostic: the readback is\n"
           "                      synchronous, so use it with --range t:t\n"
           "                      size and resolve down (1 = off, max 2). Buys back the sub-pixel\n"
           "                      detail a small output cannot sample.\n"
           "  --profile-cpu       print the main thread's per-phase frame distribution on exit\n"
           "  --profile-csv <f>   write one row per frame (every phase) to <f> on exit\n"
           "  --latency           interaction-latency report on exit (one record per interaction)\n"
           "  --latency-csv <f>   write one row per interaction to <f> on exit\n"
           "  --latency-inject <kind>:<ms>  slow a named interaction deliberately, to show the\n"
           "                      harness detects it. Its records are excluded from\n"
           "                      every distribution.\n"
           "  --capture <file>    write the last frame as a PPM image\n"
           "  --render-preview    show the frames a render is writing in the Render workspace, whatever\n"
           "                      the settings file remembers\n"
           "  --capture-ui <f>    write the editor, ImGui and all, as a PNG\n"
           "  --capture-ui-frame <n>  which frame to grab (default 90)\n"
           "  --workspace <name>        land in this workspace: overview, create, inspect,\n"
           "                            render, advanced (works without a project) or perform (goes through the\n"
           "                            Go-live gate; with a blocker it opens the sheet in the workspace you were in)\n"
           "  --capture-ui-panel <a,b>  open and raise these panels first, so a closed or\n"
           "                      tab-buried panel can be photographed; last named ends up on top\n"
           "  --capture-ui-open <a,b>  open Studio surfaces first: settings:<section> (general,\n"
           "                      assistant, agents, folders, live-picture, art-programs, filmed-takes, privacy), account-menu, view-menu, menu:<name>,\n"
           "                      notifications, palette, new-project, new-project-settings (the sheet, then\n"
           "                      Settings opened from it), save-as, sign-in:<label>,\n"
           "                      inspect-drag:<tab>[:<n>[:<word>]] (n real drags in Inspect, two if absent,\n"
           "                      the mouse-down time logged; <word> drags the Environment row\n"
           "                      whose path holds it, e.g. fog, instead of a node's first row; then that bottom tab:\n"
           "                      assets, stems, problems, history, timeline),\n"
           "                      inspect-tab:<tab> (that bottom tab, no drags), inspect-view:film (the\n"
           "                      film camera in the viewport),\n"
           "                      inspect-timeline:<list> (shots, markers or keys),\n"
           "                      inspect-select:<node|light|environment|camera>[:<name>] (a real\n"
           "                      selection in Inspect's inspector), inspect-problems (Validate, then Problems),\n"
           "                      inspect-layer:<feature>:<on|off> (a Layers switch, e.g. clouds:off)\n"
           "  --capture-ui-stay   keep running after the capture instead of quitting\n"
           "  --open-sequence <a;b;...>  open these in turn, every --open-every <n> frames (60):\n"
           "                      lab:<key>, example:<menu name> or a path; logs process memory\n"
           "  --debug-draw <list> debug overlays, comma separated: beams (every particle\n"
           "                      emitter's disc, its column's axis and where the column ends),\n"
           "                      entityOrigins, entityBounds, entityIds, skeletons, worldAxes,\n"
           "                      frustum, transformTrail, points, bounds, normals, splines,\n"
           "                      lod (the rung each instance drew at), shadowCascades,\n"
           "                      shadowCascadeSlices, shadowCasters, lights (each light's\n"
           "                      emitter, direction and the sphere of influence past which the\n"
           "                      froxel pass stops evaluating it), lightClusters (the froxel\n"
           "                      grid, colored by how many lights reach each occupied froxel).\n"
           "                      Works in --render, where there is no panel to switch them on\n"
           "  --debug-target <t>  display an auxiliary render target: normal|roughness|velocity|\n"
           "                      emission|ids|occlusion|depth|linear depth|depth edges|\n"
           "                      object depth|overdraw|fragment density|temporal history\n"
           "  --tier <t>          quality tier: preview|realtime|high|offline\n"
           "  --render-limits <m> distance detail in a render: tier|live|unlimited\n"
           "  --disable <list>    switch phases off for cost attribution, or subsystems off for\n"
           "                      forensic isolation:\n"
           "                      shadows,ao,volume,post,shadowmask,\n"
           "                      water,transparency,particles,animation,cameramotion,fxaa\n"
           "  --view <v>          the view drawn: full (default) or draft; a --render in draft is never a final\n"
           "  --draft-feature <f>=<t>  in draft, one feature's treatment: full|reduced|standin|hidden\n"
           "  --ab <phase>        headless A/B: run baseline and <phase>-disabled interleaved in\n"
           "                      this one process (A/B/A/B) and report the paired difference.\n"
           "                      --ab none compares the baseline with itself: the noise floor\n"
           "                      a phase may also be a quality arm, which changes a\n"
           "                      QualitySettings field instead of removing a pass:\n"
           "                      shadowrange, contact, pcss, maskfull,\n"
           "                      volumefull, volumepreview, volumequarter, volumesteps\n"
           "  --quality-arm <l>   apply quality arms (the --ab names) to an ordinary run, comma\n"
           "                      separated, so a frame can be captured under the arm the A/B\n"
           "                      timed -- a quality reduction has to be looked at, not only timed\n"
           "  --ab-blocks <n>     A/B pairs to run (default 2)\n"
           "  --live-frame        headless benchmark and --ab: render the LIVE editor's frame (live\n"
           "                      sky schedule, velocity on demand, compiled materials) instead of\n"
           "                      the offline frame; use it for live performance decisions\n"
           "  --bench-json <f>    write the run's machine-readable record (percentiles, counters,\n"
           "                      and the conditions that make it comparable) to <f>\n"
           "  --cluster-stats     report froxel-grid occupancy; CPU work inside the measured\n"
           "                      frames, so it perturbs the wall clock and the record says so\n"
           "  --headless          no window: offline mode, fixed-step clock, precomputed analysis\n"
           "  --fps <n>           offline frame rate (default 60)\n"
           "  --size <w>x<h>      window size in points (default: open maximized)\n"
           "  --log <level>       trace|debug|info|warn|error\n"
           "  --help\n" +
           liveProfileUsage();
}

namespace {
Result<AppOptions> parseArgsImpl(int argc, char** argv);
} // namespace

// ADR-1090: `--live-profile` takes its own flags first (app/live_profile.cpp) and maps them onto the options the two
// loops already read; everything else goes through the ordinary parser unchanged.
Result<AppOptions> parseArgs(int argc, char** argv) {
    if (!hasLiveProfileFlag(argc, argv)) {
        return parseArgsImpl(argc, argv);
    }
    std::vector<std::string> all(argv, argv + argc);
    LiveProfileArgs lp = parseLiveProfileArgs(all);
    if (!lp.error.empty()) {
        return fail("--live-profile: {}", lp.error);
    }
    std::vector<char*> rest;
    for (auto& a : lp.rest) {
        rest.push_back(a.data());
    }
    auto parsed = parseArgsImpl(static_cast<int>(rest.size()), rest.data());
    if (!parsed) {
        return parsed;
    }
    AppOptions options = std::move(*parsed);
    const LiveProfileOptions& o = lp.options;
    options.liveProfile = o;
    // ADR-2231: the profiler's `--camera` used to be written into the record and applied to nothing.
    if (!o.camera.empty()) {
        if (!options.camera.film()) {
            return fail("--live-profile --camera '{}': {} was already given", o.camera, describeRenderCamera(options.camera));
        }
        options.camera = RenderCamera::named(o.camera);
    }
    if (!options.camera.film() && o.mode == LiveProfileMode::Live && o.projection) {
        return fail("--live-profile --mode live with {}: the projection output always shows the film, so the "
                    "measured frame would not be the named one; add --projection off",
                    describeRenderCamera(options.camera));
    }
    options.liveTargetFps = static_cast<int>(std::lround(o.targetFps));
    if (const auto level = liveQualityLevelFromToken(o.quality)) {
        options.liveQuality = {true, *level};
    } else if (o.quality == "auto") {
        options.liveQuality = {true, std::nullopt};
    }
    if (!o.midi.empty()) {
        options.midi = o.midi;
    }
    if (o.mode == LiveProfileMode::Headless) {
        options.headless = true;
        options.width = o.outputWidth;
        options.height = o.outputHeight;
        options.sizeGiven = true;
        options.rangeStart = o.startSeconds;
    } else {
        if (options.headless) {
            return fail("--live-profile --mode live cannot be combined with a headless flag");
        }
        // The editor window at a fixed size, so two live profiles lay the editor out alike; the projection window
        // carries the output size (the frame renders for the projector while projecting).
        options.width = 1440;
        options.height = 900;
        options.sizeGiven = true;
        options.autoplay = true;
        // ADR-1490: --projection off measures the editor alone. Its canvas renders the output frame at Native
        // quality, exactly the output size, so the two arms render the same pixels and differ by the projection.
        options.startProjection = o.projection;
        if (!o.projection) {
            options.previewMode = ui::PreviewViewMode::OutputFrame;
        }
        if (o.capture) {
            options.capture = *o.capture; // the editor's own end-of-run capture
        }
        if (o.startSeconds > 0.0) {
            options.startAt = o.startSeconds;
        }
    }
    return options;
}

namespace {
Result<AppOptions> parseArgsImpl(int argc, char** argv) {
    AppOptions options;
    auto need = [&](int i, const char* flag) -> Result<std::string> {
        if (i + 1 >= argc) {
            return fail("{} requires a value", flag);
        }
        return std::string(argv[i + 1]);
    };
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (flagImpliesHeadless(arg)) {
            options.headless = true;
        }
        if (arg == "--help" || arg == "-h") {
            options.showHelp = true;
        } else if (arg == "--play") {
            options.autoplay = true;
        } else if (arg == "--start-at") {
            auto v = need(i, "--start-at");
            if (!v) return std::unexpected(v.error());
            try {
                options.startAt = std::stod(*v);
            } catch (...) {
                return fail("--start-at wants seconds, got '{}'", *v);
            }
            ++i;
        } else if (arg == "--headless") {
            options.headless = true;
        } else if (arg == "--audio") {
            auto v = need(i, "--audio");
            if (!v) return std::unexpected(v.error());
            options.audio = *v;
            ++i;
        } else if (arg == "--scene") {
            auto v = need(i, "--scene");
            if (!v) return std::unexpected(v.error());
            options.scene = *v;
            ++i;
        } else if (arg == "--input") {
            options.input = std::string();
            if (i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0) {
                options.input = std::string(argv[i + 1]);
                ++i;
            }
        } else if (arg == "--live") {
            options.live = true;
        } else if (arg == "--start-projection") {
            options.startProjection = true;
        } else if (arg == "--midi") {
            auto v = need(i, "--midi");
            if (!v) return std::unexpected(v.error());
            options.midi = *v;
            ++i;
        } else if (arg == "--live-capture") {
            auto v = need(i, "--live-capture");
            if (!v) return std::unexpected(v.error());
            options.liveCapture = *v;
            ++i;
        } else if (arg == "--live-capture-size") {
            auto v = need(i, "--live-capture-size");
            if (!v) return std::unexpected(v.error());
            unsigned w = 0, h = 0;
            if (std::sscanf(v->c_str(), "%ux%u", &w, &h) != 2 || w < 16 || h < 16) {
                return fail("--live-capture-size wants WxH");
            }
            options.liveCaptureWidth = w;
            options.liveCaptureHeight = h;
            ++i;
        } else if (arg == "--live-capture-every") {
            auto v = need(i, "--live-capture-every");
            if (!v) return std::unexpected(v.error());
            options.liveCaptureEvery = std::max(1, std::atoi(v->c_str()));
            ++i;
        } else if (arg == "--live-sky-rate") {
            auto v = need(i, "--live-sky-rate");
            if (!v) return std::unexpected(v.error());
            options.liveSkyRateHz = std::max(0.0, std::atof(v->c_str()));
            ++i;
        } else if (arg == "--sonic-live-log") {
            auto v = need(i, "--sonic-live-log");
            if (!v) return std::unexpected(v.error());
            options.sonicLiveLog = *v;
            ++i;
        } else if (arg == "--osc-port") {
            auto v = need(i, "--osc-port");
            if (!v) return std::unexpected(v.error());
            try {
                options.oscPort = std::stoi(*v);
            } catch (const std::exception&) {
                return fail("--osc-port expects an integer");
            }
            ++i;
        } else if (arg == "--osc-bind") {
            auto v = need(i, "--osc-bind");
            if (!v) return std::unexpected(v.error());
            if (!control::isIpv4Address(*v)) {
                return fail("--osc-bind expects an IPv4 address (127.0.0.1 = this machine only, 0.0.0.0 = every "
                            "interface), got '{}'",
                            *v);
            }
            options.oscBind = *v;
            ++i;
        } else if (arg == "--no-osc") {
            options.noOsc = true;
        } else if (arg == "--drop-pinned-overrides") {
            options.dropPinnedOverrides = true;
        } else if (arg == "--example") {
            auto v = need(i, "--example");
            if (!v) return std::unexpected(v.error());
            options.example = *v;
            ++i;
        } else if (arg == "--syphon" || arg == "--ndi") {
            auto v = need(i, arg.c_str());
            if (!v) return std::unexpected(v.error());
            if (arg == "--syphon") options.syphon = *v; else options.ndi = *v;
            ++i;
        } else if (arg == "--output") {
            auto v = need(i, "--output");
            if (!v) return std::unexpected(v.error());
            options.outputs.push_back(*v);
            ++i;
        } else if (arg == "--list-audio-devices") {
            options.listAudioDevices = true;
        } else if (arg == "--input-sources") {
            // ADR-1521: "<n>": n mono sources on channels 1..n.
            auto v = need(i, "--input-sources");
            if (!v) return std::unexpected(v.error());
            const std::string spec = *v;
            if (!spec.empty() && std::isdigit(static_cast<unsigned char>(spec[0])) == 0) {
                // ADR-1605: named sources, "<key>@<channel>[:<role>],...", channel 1-based, so a loopback run can put a
                // channel under the vocabulary a scene reads (stem.drums.*, role.drums.*) without touching the saved
                // channel map. ADR-1630: the role (drums, bass, synth, vocal, other; default other).
                std::vector<audio::InputSource> sources;
                std::size_t start = 0;
                while (start <= spec.size()) {
                    const std::size_t comma = std::min(spec.find(',', start), spec.size());
                    const std::string item = spec.substr(start, comma - start);
                    const std::size_t at = item.find('@');
                    const std::size_t colon = item.find(':', at == std::string::npos ? 0 : at);
                    const std::string key = item.substr(0, at);
                    const int channel = at == std::string::npos ? 0 : std::atoi(item.c_str() + at + 1);
                    const auto role = colon == std::string::npos
                                          ? std::optional<audio::SourceRole>(audio::SourceRole::Other)
                                          : audio::sourceRoleFromName(std::string_view(item).substr(colon + 1));
                    const bool keyOk = !key.empty() && std::all_of(key.begin(), key.end(), [](char c) {
                        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
                    });
                    if (!keyOk || channel < 1 || channel > 64 || !role) {
                        return fail("--input-sources: expected <key>@<channel>[:<role>],... with key [a-z0-9_]+, "
                                    "1 <= channel <= 64 and role drums, bass, synth, vocal or other, got '{}'",
                                    item);
                    }
                    sources.push_back(
                        {.key = key, .label = key, .channel = static_cast<std::uint32_t>(channel - 1), .role = *role});
                    start = comma + 1;
                }
                options.inputSources = std::move(sources);
                ++i;
                continue;
            }
            const int n = std::atoi(spec.c_str());
            if (n < 1 || n > 64 || spec.find_first_not_of("0123456789") != std::string::npos) {
                return fail("--input-sources: expected <n> with 1 <= n <= 64, got '{}'", spec);
            }
            std::vector<audio::InputSource> sources;
            for (int c = 0; c < n; ++c) {
                sources.push_back({.key = "in" + std::to_string(c + 1), .label = "Input " + std::to_string(c + 1),
                                   .channel = static_cast<std::uint32_t>(c)});
            }
            options.inputSources = std::move(sources);
            ++i;
        } else if (arg == "--input-meter") {
            auto v = need(i, "--input-meter");
            if (!v) return std::unexpected(v.error());
            options.inputMeter = *v;
            ++i;
            if (i + 1 < argc && std::isdigit(static_cast<unsigned char>(argv[i + 1][0]))) {
                options.inputMeterSeconds = std::max(1.0, std::atof(argv[i + 1]));
                ++i;
            }
        } else if (arg == "--labs") {
            options.listLabs = true;
        } else if (arg == "--lab-case") {
            auto v = need(i, "--lab-case");
            if (!v) return std::unexpected(v.error());
            auto resolved = labs::resolveCaseSpec(*v, labs::repositoryRoot());
            if (!resolved) return std::unexpected(resolved.error());
            // ADR-275. A case may be written down before the unit that makes it answerable exists.
            // Refusing here, by name, is the point: opening the fixture anyway would show somebody
            // a scene in which the thing they came to look at is not happening, and leave them to
            // work out why.
            if (!resolved->runnable()) {
                return fail("{} case {} ({}) cannot be run yet: it is waiting on {}", resolved->lab,
                            resolved->number, resolved->title, resolved->blockedBy);
            }
            options.labCase = *resolved;
            ++i;
        } else if (arg == "--camera" || arg == "--camera-pose") {
            auto v = need(i, arg.c_str());
            if (!v) return std::unexpected(v.error());
            if (!options.camera.film()) {
                return fail("{}: a run looks through one camera, and {} was already given", arg,
                            describeRenderCamera(options.camera));
            }
            if (arg == "--camera") {
                if (v->empty()) return fail("--camera needs a camera name");
                options.camera = RenderCamera::named(std::string(*v));
            } else {
                auto pose = parseCameraPose(*v);
                if (!pose) return std::unexpected(pose.error());
                options.camera = *pose;
            }
            ++i;
        } else if (arg == "--list-midi") {
            options.listMidi = true;
        } else if (arg == "--render") {
            auto v = need(i, "--render");
            if (!v) return std::unexpected(v.error());
            options.render = *v;
            ++i;
        } else if (arg == "--hybrid") {
            auto v = need(i, "--hybrid");
            if (!v) return std::unexpected(v.error());
            options.hybrid = *v;
            ++i;
        } else if (arg == "--pathtrace") {
            auto v = need(i, "--pathtrace");
            if (!v) return std::unexpected(v.error());
            options.pathtrace = *v;
            ++i;
        } else if (arg == "--pt-samples") {
            auto v = need(i, "--pt-samples");
            if (!v) return std::unexpected(v.error());
            options.ptSamples = static_cast<std::uint32_t>(std::strtoul(v->c_str(), nullptr, 10));
            ++i;
        } else if (arg == "--pt-depth") {
            auto v = need(i, "--pt-depth");
            if (!v) return std::unexpected(v.error());
            options.ptDepth = static_cast<std::uint32_t>(std::strtoul(v->c_str(), nullptr, 10));
            ++i;
        } else if (arg == "--pt-seconds") {
            auto v = need(i, "--pt-seconds");
            if (!v) return std::unexpected(v.error());
            options.ptSeconds = std::strtod(v->c_str(), nullptr);
            ++i;
        } else if (arg == "--pt-seed") {
            auto v = need(i, "--pt-seed");
            if (!v) return std::unexpected(v.error());
            options.ptSeed = std::strtoull(v->c_str(), nullptr, 10);
            ++i;
        } else if (arg == "--pt-threads") {
            auto v = need(i, "--pt-threads");
            if (!v) return std::unexpected(v.error());
            options.ptThreads = static_cast<unsigned>(std::strtoul(v->c_str(), nullptr, 10));
            ++i;
        } else if (arg == "--pt-denoise") {
            options.ptDenoise = true;
        } else if (arg == "--resume") {
            options.resume = true;
        } else if (arg == "--no-supervise") {
            options.noSupervise = true;
        } else if (arg == "--no-pt-denoise") {
            options.ptDenoise = false; // ADR-2490: a raw hybrid in a build that would denoise by default
        } else if (arg == "--pt-aovs") {
            options.ptAovs = true;
        } else if (arg == "--pt-probe") {
            options.ptProbe = true;
        } else if (arg == "--pt-rebuild-bvh") {
            options.ptRebuildBvh = true;
        } else if (arg == "--queue") {
            auto v = need(i, "--queue");
            if (!v) return std::unexpected(v.error());
            options.queue = *v;
            ++i;
        } else if (arg == "--format") {
            auto v = need(i, "--format");
            if (!v) return std::unexpected(v.error());
            if (*v == "png" || *v == "sequence") {
                options.renderOutput = RenderOutput::PngSequence;
            } else if (*v == "exr") {
                options.renderOutput = RenderOutput::ExrSequence;
            } else if (*v == "video") {
                options.renderOutput = RenderOutput::Video;
            } else {
                return fail("--output expects png, exr or video");
            }
            ++i;
        } else if (arg == "--range") {
            auto v = need(i, "--range");
            if (!v) return std::unexpected(v.error());
            const auto colon = v->find(':');
            if (colon == std::string::npos) return fail("--range expects <a>:<b>");
            try {
                if (colon > 0) options.rangeStart = std::stod(v->substr(0, colon));
                if (colon + 1 < v->size()) options.rangeEnd = std::stod(v->substr(colon + 1));
            } catch (const std::exception&) {
                return fail("--range expects numbers");
            }
            ++i;
        } else if (arg == "--codec") {
            auto v = need(i, "--codec");
            if (!v) return std::unexpected(v.error());
            options.codec = *v;
            ++i;
        } else if (arg == "--quality") {
            auto v = need(i, "--quality");
            if (!v) return std::unexpected(v.error());
            try {
                options.quality = std::stoi(*v);
            } catch (const std::exception&) {
                return fail("--quality expects an integer");
            }
            ++i;
        } else if (arg == "--export-project") {
            auto v = need(i, "--export-project");
            if (!v) return std::unexpected(v.error());
            options.exportProject = *v;
            ++i;
        } else if (arg == "--with-sources") {
            options.exportBoxes.sources = true;
        } else if (arg == "--with-videos") {
            options.exportBoxes.videos = true;
        } else if (arg == "--with-recordings") {
            options.exportBoxes.recordings = true;
        } else if (arg == "--export-order") { // Studio's own, not in the help
            auto v = need(i, "--export-order");
            if (!v) return std::unexpected(v.error());
            options.exportOrder = *v;
            ++i;
        } else if (arg == "--composition") {
            auto v = need(i, "--composition");
            if (!v) return std::unexpected(v.error());
            options.composition = *v;
            ++i;
        } else if (arg == "--env") {
            auto v = need(i, "--env");
            if (!v) return std::unexpected(v.error());
            options.environment = *v;
            ++i;
        } else if (arg == "--shader" || arg == "--post") {
            auto v = need(i, arg.c_str());
            if (!v) return std::unexpected(v.error());
            options.shaders.emplace_back(*v, arg == "--post");
            ++i;
        } else if (arg == "--project") {
            auto v = need(i, "--project");
            if (!v) return std::unexpected(v.error());
            auto file = package::projectFileOf(*v); // ADR-3411: a package, or a project's folder
            if (!file) return std::unexpected(file.error());
            options.project = *file;
            ++i;
        } else if (arg == "--audit-routes") {
            auto v = need(i, "--audit-routes");
            if (!v) return std::unexpected(v.error());
            options.auditRoutes = *v;
            ++i;
        } else if (arg == "--sonic-trace") {
            auto v = need(i, "--sonic-trace");
            if (!v) return std::unexpected(v.error());
            options.sonicTrace = *v;
            ++i;
        } else if (arg == "--trace-finals") {
            options.traceFinals = true;
        } else if (arg == "--propose-reactivity") {
            auto v = need(i, "--propose-reactivity");
            if (!v) return std::unexpected(v.error());
            options.proposeReactivity = *v;
            ++i;
        } else if (arg == "--direct") {
            options.directCamera = true;
        } else if (arg == "--director") {
            auto v = need(i, "--director");
            if (!v) return std::unexpected(v.error());
            options.directorSettings = *v;
            options.directCamera = true;
            ++i;
        } else if (arg == "--song-plan") {
            auto v = need(i, "--song-plan");
            if (!v) return std::unexpected(v.error());
            options.songPlan = *v;
            ++i;
        } else if (arg == "--cut-report") {
            auto v = need(i, "--cut-report");
            if (!v) return std::unexpected(v.error());
            options.cutReport = *v;
            ++i;
        } else if (arg == "--critic") {
            auto v = need(i, "--critic");
            if (!v) return std::unexpected(v.error());
            options.critic = *v;
            ++i;
        } else if (arg == "--critic-url") {
            auto v = need(i, "--critic-url");
            if (!v) return std::unexpected(v.error());
            options.criticUrl = *v;
            ++i;
        } else if (arg == "--plan") {
            auto v = need(i, "--plan");
            if (!v) return std::unexpected(v.error());
            options.plan = *v;
            ++i;
        } else if (arg == "--plan-report") {
            auto v = need(i, "--plan-report");
            if (!v) return std::unexpected(v.error());
            options.planReport = *v;
            ++i;
        } else if (arg == "--generate") {
            auto v = need(i, "--generate");
            if (!v) return std::unexpected(v.error());
            options.generateRecipe = *v;
            ++i;
        } else if (arg == "--save-project") {
            auto v = need(i, "--save-project");
            if (!v) return std::unexpected(v.error());
            options.saveProject = *v;
            ++i;
        } else if (arg == "--save-scene") {
            auto v = need(i, "--save-scene");
            if (!v) return std::unexpected(v.error());
            options.saveScene = *v;
            ++i;
        } else if (arg == "--capture") {
            auto v = need(i, "--capture");
            if (!v) return std::unexpected(v.error());
            options.capture = *v;
            ++i;
        } else if (arg == "--render-preview") {
            options.renderPreview = true;
        } else if (arg == "--capture-ui") {
            auto v = need(i, "--capture-ui");
            if (!v) return std::unexpected(v.error());
            options.captureUi = *v;
            ++i;
        } else if (arg == "--capture-ui-frame") {
            auto v = need(i, "--capture-ui-frame");
            if (!v) return std::unexpected(v.error());
            options.captureUiFrame = std::max(1, std::atoi(v->c_str()));
            ++i;
        } else if (arg == "--workspace") {
            auto v = need(i, "--workspace");
            if (!v) return std::unexpected(v.error());
            const ui::shell::WorkspaceDef* w = ui::shell::findWorkspace(*v);
            if (w == nullptr || w->kind == ui::shell::WorkspaceKind::State) {
                return fail("--workspace: '{}' is not a workspace (overview, create, inspect, render, advanced, "
                            "perform)",
                            *v);
            }
            options.startWorkspace = *v;
            ++i;
        } else if (arg == "--capture-ui-panel") {
            auto v = need(i, "--capture-ui-panel");
            if (!v) return std::unexpected(v.error());
            // Comma-separated, so one flag can raise a whole tab group's worth in one run and the
            // last one named is the one on top.
            for (std::size_t start = 0; start <= v->size();) {
                const std::size_t comma = v->find(',', start);
                std::string one = v->substr(start, comma == std::string::npos ? std::string::npos
                                                                              : comma - start);
                if (!one.empty()) {
                    options.captureUiPanels.push_back(std::move(one));
                }
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
            ++i;
        } else if (arg == "--open-sequence") {
            auto v = need(i, "--open-sequence");
            if (!v) return std::unexpected(v.error());
            for (std::size_t start = 0; start <= v->size();) {
                const std::size_t semi = v->find(';', start);
                const std::size_t end = semi == std::string::npos ? v->size() : semi;
                if (end > start) {
                    options.openSequence.push_back(v->substr(start, end - start));
                }
                start = end + 1;
            }
            ++i;
        } else if (arg == "--open-every") {
            auto v = need(i, "--open-every");
            if (!v) return std::unexpected(v.error());
            options.openEvery = std::max(2, std::atoi(v->c_str()));
            ++i;
        } else if (arg == "--capture-ui-open") {
            auto v = need(i, "--capture-ui-open");
            if (!v) return std::unexpected(v.error());
            for (std::size_t start = 0; start <= v->size();) {
                const std::size_t comma = v->find(',', start);
                std::string one = v->substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                if (!one.empty()) {
                    options.captureUiOpen.push_back(std::move(one));
                }
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
            ++i;
        } else if (arg == "--capture-ui-stay") {
            options.captureUiQuit = false;
        } else if (arg == "--debug-draw") {
            auto v = need(i, "--debug-draw");
            if (!v) return std::unexpected(v.error());
            options.debugDraw = *v;
            ++i;
        } else if (arg == "--debug-target") {
            auto v = need(i, "--debug-target");
            if (!v) return std::unexpected(v.error());
            options.debugTarget = *v;
            ++i;
        } else if (arg == "--tier") {
            auto v = need(i, "--tier");
            if (!v) return std::unexpected(v.error());
            options.qualityTier = *v;
            ++i;
        } else if (arg == "--render-limits") {
            auto v = need(i, "--render-limits");
            if (!v) return std::unexpected(v.error());
            options.renderLimits = *v;
            ++i;
        } else if (arg == "--disable") {
            auto v = need(i, "--disable");
            if (!v) return std::unexpected(v.error());
            options.disablePasses = *v;
            ++i;
        } else if (arg == "--view") {
            auto v = need(i, "--view");
            if (!v) return std::unexpected(v.error());
            if (!rendering::viewModeFromName(*v)) {
                return fail("--view expects full or draft, got '{}'", *v);
            }
            options.viewMode = *v;
            ++i;
        } else if (arg == "--draft-feature") {
            auto v = need(i, "--draft-feature");
            if (!v) return std::unexpected(v.error());
            const auto eq = v->find('=');
            if (eq == std::string::npos || !rendering::draftTreatmentFromName(v->substr(eq + 1))) {
                return fail("--draft-feature expects <feature>=full|reduced|standin|hidden, got '{}'", *v);
            }
            options.draftFeatures.push_back(*v);
            ++i;
        } else if (arg == "--ab") {
            auto v = need(i, "--ab");
            if (!v) return std::unexpected(v.error());
            options.abArm = *v;
            ++i;
        } else if (arg == "--quality-arm") {
            auto v = need(i, "--quality-arm");
            if (!v) {
                return std::unexpected(v.error());
            }
            options.qualityArms = *v;
            ++i;
        } else if (arg == "--live-frame") {
            options.liveFrame = true; // ADR-1809
        } else if (arg == "--ab-blocks") {
            auto v = need(i, "--ab-blocks");
            if (!v) return std::unexpected(v.error());
            options.abBlocks = std::max(1, std::atoi(v->c_str()));
            ++i;
        } else if (arg == "--bench-json") {
            auto v = need(i, "--bench-json");
            if (!v) return std::unexpected(v.error());
            options.benchJson = *v;
            ++i;
        } else if (arg == "--cluster-stats") {
            options.clusterStats = true;
        } else if (arg == "--stress") {
            auto v = need(i, "--stress");
            if (!v) return std::unexpected(v.error());
            options.stressSeed = static_cast<std::uint64_t>(std::atoll(v->c_str()));
            if (options.stressSeed == 0) return fail("--stress seed must be > 0");
            ++i;
        } else if (arg == "--ai-prompt") {
            auto v = need(i, "--ai-prompt");
            if (!v) return std::unexpected(v.error());
            options.aiPrompt = *v;
            ++i;
        } else if (arg == "--ai-script") {
            auto v = need(i, "--ai-script");
            if (!v) return std::unexpected(v.error());
            options.aiScript = std::filesystem::path(*v);
            ++i;
        } else if (arg == "--ui-script") {
            auto v = need(i, "--ui-script");
            if (!v) return std::unexpected(v.error());
            if (!parseUiScript(*v)) {
                return fail("--ui-script '{}' is not an arm; expected some of {}", *v, uiScriptNames());
            }
            options.uiScript = *v;
            ++i;
        } else if (arg == "--demo-out") {
            auto v = need(i, "--demo-out");
            if (!v) return std::unexpected(v.error());
            options.demoOut = *v;
            ++i;
        } else if (arg == "--e2e") {
            auto v = need(i, "--e2e");
            if (!v) return std::unexpected(v.error());
            options.e2eFilter = *v;
            options.uiScript = "e2e";
            ++i;
        } else if (arg == "--e2e-out") {
            auto v = need(i, "--e2e-out");
            if (!v) return std::unexpected(v.error());
            options.e2eOut = std::filesystem::path(*v);
            ++i;
        } else if (arg == "--ui-ab") {
            auto v = need(i, "--ui-ab");
            if (!v) return std::unexpected(v.error());
            // Every arm is validated here rather than at the first switch: a typo in arm four of a
            // six-arm run must not be discovered after four hundred frames of measuring.
            for (const std::string& armSpec : splitList(*v, ':')) {
                if (!parseUiScript(parseUiAbArm(armSpec).script)) {
                    return fail("--ui-ab arm '{}' is not an arm; expected some of {}, optionally "
                                "suffixed '+legacy', '+skynow' and/or '+seeknow'",
                                armSpec, uiScriptNames());
                }
            }
            options.uiAb = *v;
            ++i;
        } else if (arg == "--ui-ab-frames" || arg == "--ui-ab-blocks" || arg == "--ui-ab-settle") {
            auto v = need(i, arg.c_str());
            if (!v) return std::unexpected(v.error());
            int n = 0;
            try {
                n = std::stoi(*v);
            } catch (const std::exception&) {
                return fail("{} expects an integer", arg);
            }
            if (n < 0) {
                return fail("{} expects a non-negative integer", arg);
            }
            if (arg == "--ui-ab-frames") options.uiAbFrames = std::max(1, n);
            else if (arg == "--ui-ab-blocks") options.uiAbBlocks = std::max(1, n);
            else options.uiAbSettle = n;
            ++i;
        } else if (arg == "--sim-checkpoint-mb") {
            auto v = need(i, "--sim-checkpoint-mb");
            if (!v) return std::unexpected(v.error());
            const long n = std::strtol(v->c_str(), nullptr, 10);
            if (n < 0 || n > 65536) {
                return fail("--sim-checkpoint-mb must be 0 to 65536, got '{}'", *v);
            }
            options.simCheckpointMb = static_cast<std::uint64_t>(n);
            ++i;
        } else if (arg == "--no-pre-roll") {
            options.noPreRoll = true; // ADR-2235: a quick preview's opt-out, recorded in the render's log and result
        } else if (arg == "--particle-warmup") {
            auto v = need(i, "--particle-warmup");
            if (!v) return std::unexpected(v.error());
            const long n = std::strtol(v->c_str(), nullptr, 10);
            if (n < 0 || n > static_cast<long>(rendering::ParticleRenderer::kMaxWarmUpFrames)) {
                return fail("--particle-warmup must be 0 to {}, got '{}'",
                            rendering::ParticleRenderer::kMaxWarmUpFrames, *v);
            }
            options.particleWarmUpFrames = static_cast<std::uint32_t>(n);
            ++i;
        } else if (arg == "--supersample") {
            auto v = need(i, "--supersample");
            if (!v) return std::unexpected(v.error());
            const float asked = std::strtof(v->c_str(), nullptr);
            if (!(asked >= 1.0f && asked <= 2.0f)) {
                return fail("--supersample must be 1 (off) to 2, got '{}'", *v);
            }
            options.supersample = asked;
            ++i;
        } else if (arg == "--viewport-matches-render") {
            options.liftViewportLimits = true;
        } else if (arg == "--parked-clock") {
            auto v = need(i, "--parked-clock");
            if (!v) return std::unexpected(v.error());
            if (*v == "ambient") {
                options.parkedClock = TimePolicy::StoppedAmbient;
            } else if (*v == "frozen") {
                options.parkedClock = TimePolicy::StoppedFrozen;
            } else {
                return fail("--parked-clock expects ambient or frozen, got '{}'", *v);
            }
            ++i;
        } else if (arg == "--adaptive-scale") {
            auto v = need(i, "--adaptive-scale");
            if (!v) return std::unexpected(v.error());
            if (*v == "on" || *v == "1" || *v == "true") {
                options.liveQuality = {true, std::nullopt};
            } else if (*v == "off" || *v == "0" || *v == "false") {
                options.liveQuality = {true, LiveQualityLevel::Ultra};
            } else {
                return fail("--adaptive-scale expects on or off, got '{}'", *v);
            }
            ++i;
        } else if (arg == "--live-quality") {
            auto v = need(i, "--live-quality");
            if (!v) return std::unexpected(v.error());
            if (*v == "auto") {
                options.liveQuality = {true, std::nullopt};
            } else if (const auto level = liveQualityLevelFromToken(*v)) {
                options.liveQuality = {true, *level};
            } else {
                return fail("--live-quality expects auto, ultra, high, medium, low or emergency, got '{}'", *v);
            }
            ++i;
        } else if (arg == "--live-target") {
            auto v = need(i, "--live-target");
            if (!v) return std::unexpected(v.error());
            options.liveTargetFps = std::atoi(v->c_str());
            if (options.liveTargetFps < kLiveTargetFpsMin || options.liveTargetFps > kLiveTargetFpsMax) {
                return fail("--live-target must be between {} and {} fps, got '{}'", kLiveTargetFpsMin,
                            kLiveTargetFpsMax, *v);
            }
            ++i;
        } else if (arg == "--live-frame-cap") {
            auto v = need(i, "--live-frame-cap");
            if (!v) return std::unexpected(v.error());
            if (*v != "on" && *v != "off") {
                return fail("--live-frame-cap expects on or off, got '{}'", *v);
            }
            options.liveFrameCap = *v == "on";
            ++i;
        } else if (arg == "--live-late-latch") {
            auto v = need(i, "--live-late-latch");
            if (!v) return std::unexpected(v.error());
            if (*v != "on" && *v != "off") {
                return fail("--live-late-latch expects on or off, got '{}'", *v);
            }
            options.liveLateLatch = *v == "on";
            ++i;
        } else if (arg == "--live-vsync-align") {
            auto v = need(i, "--live-vsync-align");
            if (!v) return std::unexpected(v.error());
            if (*v != "on" && *v != "off") {
                char* end = nullptr;
                const double room = std::strtod(v->c_str(), &end);
                if (end == v->c_str() || *end != '\0' || !(room >= 0.0 && room <= 16.0)) {
                    return fail("--live-vsync-align expects on, off, or 0 to 16 milliseconds of fixed room, got '{}'", *v);
                }
                options.liveVsyncRoomMs = room;
            }
            options.liveVsyncAlign = *v != "off";
            ++i;
        } else if (arg == "--adaptive-floor") {
            auto v = need(i, "--adaptive-floor");
            if (!v) return std::unexpected(v.error());
            options.adaptiveFloor = std::strtof(v->c_str(), nullptr);
            if (!(options.adaptiveFloor >= kLiveScaleFloorMin) || options.adaptiveFloor > 1.0f) {
                return fail("--adaptive-floor must be between {} and 1, got '{}'", kLiveScaleFloorMin, *v);
            }
            ++i;
        } else if (arg == "--live-aa") {
            auto v = need(i, "--live-aa");
            if (!v) return std::unexpected(v.error());
            if (*v != "fxaa" && *v != "off") {
                return fail("--live-aa must be fxaa or off, got '{}'", *v);
            }
            options.liveAntialias = *v == "fxaa";
            ++i;
        } else if (arg == "--preview-mode") {
            // ADR-246. Exists so the output preview can be driven by the scripted-interaction
            // driver and by a benchmark arm: the mode is otherwise only reachable from a toolbar,
            // and a UI mode that can only be entered by hand is a UI mode nobody measures.
            auto v = need(i, "--preview-mode");
            if (!v) return std::unexpected(v.error());
            ui::PreviewViewMode mode{};
            if (!ui::previewViewModeFromName(*v, mode)) {
                return fail("--preview-mode must be workspace, outputFrame or outputPreview, got '{}'",
                            *v);
            }
            options.previewMode = mode;
            ++i;
        } else if (arg == "--aov") {
            auto v = need(i, "--aov");
            if (!v) return std::unexpected(v.error());
            options.aovs = *v;
            ++i;
        } else if (arg == "--post-stages") {
            // ADR-277. Not a setting the project keeps: a diagnostic, like --debug-draw, that
            // names where this run should put the chain's intermediates.
            auto v = need(i, "--post-stages");
            if (!v) return std::unexpected(v.error());
            options.postStages = std::filesystem::path(*v);
            ++i;
        } else if (arg == "--canvas-size") {
            // ADR-2363: a measurement can name the render target it needs, instead of hoping the window and the
            // dock layout produce it.
            auto v = need(i, "--canvas-size");
            if (!v) return std::unexpected(v.error());
            unsigned w = 0;
            unsigned h = 0;
            if (std::sscanf(v->c_str(), "%ux%u", &w, &h) != 2 || w < 16 || h < 16 || w > 16384 || h > 16384) {
                return fail("--canvas-size expects <w>x<h> in pixels, each 16 to 16384, got '{}'", *v);
            }
            options.canvasSize = std::make_pair(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h));
            ++i;
        } else if (arg == "--canvas-scale") {
            auto v = need(i, "--canvas-scale");
            if (!v) return std::unexpected(v.error());
            options.canvasScale = std::strtof(v->c_str(), nullptr);
            if (options.canvasScale < 0.25f || options.canvasScale > 1.0f) {
                return fail("--canvas-scale must be between 0.25 and 1.0");
            }
            ++i;
        } else if (arg == "--profile-cpu") {
            options.profileCpu = true;
        } else if (arg == "--profile-csv") {
            auto v = need(i, "--profile-csv");
            if (!v) return std::unexpected(v.error());
            options.profileCsv = std::filesystem::path(*v);
            options.profileCpu = true;
            ++i;
        } else if (arg == "--latency") {
            options.latencyReport = true;
        } else if (arg == "--latency-csv") {
            auto v = need(i, "--latency-csv");
            if (!v) return std::unexpected(v.error());
            options.latencyCsv = std::filesystem::path(*v);
            options.latencyReport = true;
            ++i;
        } else if (arg == "--latency-inject") {
            auto v = need(i, "--latency-inject");
            if (!v) return std::unexpected(v.error());
            const std::string spec = *v;
            const std::size_t colon = spec.rfind(':');
            if (colon == std::string::npos) {
                return std::unexpected(
                    Error{fmt::format("--latency-inject wants <kind>:<ms>, got '{}'", spec)});
            }
            const std::string kind = spec.substr(0, colon);
            // Refused rather than defaulted. A mistyped kind that silently slowed the first
            // enumerator would produce a calibration run that proves the instrument can see a
            // slowdown in an interaction nobody asked about -- which is the exact failure the
            // control exists to rule out.
            if (!core::interactionFromName(kind)) {
                return std::unexpected(
                    Error{fmt::format("--latency-inject: no such interaction '{}'", kind)});
            }
            double ms = 0.0;
            try {
                ms = std::stod(spec.substr(colon + 1));
            } catch (const std::exception&) {
                return std::unexpected(
                    Error{fmt::format("--latency-inject: '{}' is not a number of milliseconds",
                                      spec.substr(colon + 1))});
            }
            options.latencyInject.emplace_back(kind, ms);
            options.latencyReport = true;
            ++i;
        } else if (arg == "--frames") {
            auto v = need(i, "--frames");
            if (!v) return std::unexpected(v.error());
            options.frames = std::atoi(v->c_str());
            ++i;
        } else if (arg == "--fps") {
            auto v = need(i, "--fps");
            if (!v) return std::unexpected(v.error());
            options.offlineFps = std::atof(v->c_str());
            if (options.offlineFps <= 0.0) return fail("--fps must be positive");
            options.fpsGiven = true;
            ++i;
        } else if (arg == "--size") {
            auto v = need(i, "--size");
            if (!v) return std::unexpected(v.error());
            unsigned w = 0;
            unsigned h = 0;
            if (std::sscanf(v->c_str(), "%ux%u", &w, &h) != 2 || w == 0 || h == 0) {
                return fail("--size expects <w>x<h>");
            }
            options.width = w;
            options.height = h;
            options.sizeGiven = true;
            options.renderWidth = w;
            options.renderHeight = h;
            ++i;
        } else if (arg == "--log") {
            auto v = need(i, "--log");
            if (!v) return std::unexpected(v.error());
            const std::string level = *v;
            if (level == "trace") options.logLevel = log::Level::Trace;
            else if (level == "debug") options.logLevel = log::Level::Debug;
            else if (level == "info") options.logLevel = log::Level::Info;
            else if (level == "warn") options.logLevel = log::Level::Warn;
            else if (level == "error") options.logLevel = log::Level::Error;
            else return fail("unknown log level '{}'", level);
            ++i;
        } else {
            return fail("unknown argument '{}'\n{}", arg, usageText());
        }
    }
    // A lab case is a set of flags with a number for a name (spec 32). Applying it HERE, rather
    // than anywhere downstream, is what makes that true: everything below this line sees a plain
    // set of options and cannot behave differently because a case was named. A flag written
    // explicitly beside `--lab-case` wins, because the case is the starting point of an
    // investigation and the thing a person then varies is the flag they typed.
    if (options.labCase) {
        const labs::LabCase& c = *options.labCase;
        const std::filesystem::path fixture = labs::repositoryRoot() / c.fixture;
        // `.scene.json` is a composition; anything else `--project` loads. The extension is what
        // `Engine::loadFile` routes on, so this is the same rule and not a second one.
        const std::string name = fixture.filename().string();
        const bool isScene = name.size() > 11 && name.substr(name.size() - 11) == ".scene.json";
        if (isScene) {
            if (!options.composition) options.composition = fixture;
        } else if (!options.project) {
            options.project = fixture;
        }
        if (!options.renderWidth) options.renderWidth = c.width;
        if (!options.renderHeight) options.renderHeight = c.height;
        if (!options.fpsGiven) {
            options.offlineFps = c.fps;
            options.fpsGiven = true;
        }
        if (options.qualityTier.empty()) options.qualityTier = c.tier;
        if (options.disablePasses.empty()) {
            for (const std::string& arm : c.disable) {
                options.disablePasses += (options.disablePasses.empty() ? "" : ",") + arm;
            }
        }
        if (options.qualityArms.empty()) {
            for (const std::string& arm : c.qualityArms) {
                options.qualityArms += (options.qualityArms.empty() ? "" : ",") + arm;
            }
        }
        if (!options.aovs && !c.aovs.empty()) {
            std::string list;
            for (const std::string& aov : c.aovs) {
                list += (list.empty() ? "" : ",") + aov;
            }
            options.aovs = list;
        }
        if (c.supersample != 1.0 && !options.supersample) {
            options.supersample = static_cast<float>(c.supersample);
        }
        // ADR-2231: a case is one frame at its time, and a render of it is that frame. `--lab-case <c> --render` rendered
        // the fixture's whole default range from 0 instead (the time was only a seek for the editor), while the
        // logged reproduce line said `--range t:t` -- two commands for one case that drew different frames.
        if (options.render && !options.rangeStart && !options.rangeEnd) {
            options.rangeStart = c.timeSeconds;
            options.rangeEnd = c.timeSeconds;
        }
        // ADR-2231: the case's camera. It was parsed and saved and applied by nothing, so every case that set one
        // reproduced through the fixture's own camera. A `--camera` typed beside the case wins, like every other flag.
        if (options.camera.film()) {
            if (!c.cameraName.empty()) {
                options.camera = RenderCamera::named(c.cameraName);
            } else if (c.hasCamera) {
                const float eye[3] = {c.eye.x, c.eye.y, c.eye.z};
                const float aim[3] = {c.aim.x, c.aim.y, c.aim.z};
                options.camera = RenderCamera::pose(eye, aim);
            }
        }
    }
    // ADR-277, and ADR-225's rule: a flag the program then ignores is worse than one it refuses.
    // The post-stage capture lives in RenderJob, so without a render there is nothing to arm and
    // the directory would be created and left empty.
    if (!options.postStages.empty() && !options.render && !options.queue) {
        return fail("--post-stages needs --render (or --queue): the capture is part of an offline "
                    "render job and there is nothing to arm without one");
    }
    // ADR-923, the same rule: a report of a cut nobody asked for would be written by nothing.
    if (options.cutReport && !options.directCamera) {
        return fail("--cut-report needs --direct or --director mode=song: it reports the cut that run makes");
    }
    return options;
}
} // namespace

Application::Application() = default;
Application::~Application() {
    // ADR-1392: each step of the teardown is timed, and a slow one is named. "Quitting is slow after several projects"
    // was intermittent (0.1 s to 39 s for the same sequence), and only a name says which member was waited on.
    auto step = [last = std::chrono::steady_clock::now()](const char* what) mutable {
        const auto now = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(now - last).count();
        if (ms >= 50.0) {
            log::info("shutdown: {} took {:.0f} ms", what, ms);
        }
        last = now;
    };
    // Releasing the device waits for any pipeline still compiling (a render's, started just before the quit: up to 20 s
    // on a cold machine). The window goes now rather than standing there unanswering.
    if (const auto compiles = gpu::pipelineCompileProgress(); window_ != nullptr && compiles.started > compiles.landed) {
        window_->hide();
    }
    // Destruction order matters: UI before GPU context, renderer before context, window last.
    // The control plane goes first of all: it cancels the running task and waits for it, and both
    // the panel (a raw pointer) and the engine (a reference) outlive it only if it goes now.
    if (updates_ != nullptr) { // ADR-3417: a prepared version installs when this process has ended
        othersLookedAt_ = 0.0;
        (void)updates_->quitting();
        updates_.reset();
        if (std::exchange(startCounts_, false)) {
            updates::startedWell(updates::keptFolder()); // it came as far as an ordinary quit
        }
    }
    saveMidiRig(true); // ADR-1705: an edit made in the last second
    cleanup_.reset(); // ADR-3385: stops between two files
    if (autosaver_ != nullptr) {
        if (!keepRecovery_) {
            autosaver_->closed(); // ADR-3351: an ordinary quit needs no recovery copy
        }
        autosaver_.reset();   // before the engine it watches
    }
    e2e_.reset();      // ADR-2690: it holds hooks on the window and the ImGui layer
    // ADR-2268: the operator's client first (its runner thread is joined; a call still queued is withdrawn), then its
    // session (an open gesture is rolled back while the host queue still runs), all before the control plane.
    setup_.reset();   // ADR-2426
    perform_.reset(); // ADR-2416: it calls through the operator's client
    performerPort_.reset();
    performController_.reset();
    render_.reset();  // ADR-2398: likewise
    edit_.reset();    // it holds the inspect workspace and calls through the operator's client
    draft_.reset();   // 114 D2: it calls through the operator's client
    inspect_.reset(); // ADR-2365: it calls through the operator's client
    if (create_ != nullptr) {
        create_->keepDrafts(); // a note half written is there on return
    }
    create_.reset();
    imageCache_.reset(); // ADR-2360: its texture before the device; its decode thread joined
    homeImageCache_.reset();
    viewerImageCache_.reset();
    clipTextures_.reset();
    exporting::Exporter::shared().stopAndWait(); // ADR-3413: its process ends with this one
    projectUi_.reset(); // ADR-2272: it calls through the operator's client
    gizmoSession_.reset(); // ADR-2423: an open drag is rolled back through the client, before the client goes
    operatorPoller_.reset();
    operatorClient_.reset();
    jobFeed_ = ui::session::JobFeed{};
    operator_.reset();
    step("operator_");
    ai_.reset();
    step("ai_");
    if (!aiScriptConfigDir_.empty()) { // the scripted run's throwaway account folder, after the plane that used it
        std::error_code ec;
        std::filesystem::remove_all(aiScriptConfigDir_, ec);
    }
    panel_.reset();
    step("panel_");
    store_.reset(); // ADR-2364: after the panel, whose world editor holds a reference to the store's selection
    step("store_");
    worldBuilder_.reset();
    step("worldBuilder_");
    power_.reset();
    powerHost_.reset();
    jobs_.reset();
    step("jobs_");
    // The offline job, and it was missing from this list (ADR-364). A `RenderJob` owns a
    // `gpu::ReadbackRing` whose destructor calls `Context::waitFor` on an outstanding map; a
    // `unique_ptr` member destroys in reverse declaration order, and `job_` is declared at :346
    // against `context_` at :394, so the context went FIRST and the ring then waited on a Dawn
    // instance that no longer existed. Measured: an in-window render plus `--frames n` with n small
    // enough that the render is still in flight segfaults in
    // `ReadbackRing::~ReadbackRing -> Context::waitFor -> InstanceBase::APIWaitAny`, with the
    // report naming a pointer-authentication failure. It reproduces on a pristine `main` build at
    // 1cdfb84a, so it is not this branch's -- but this is the list whose comment claims to own
    // destruction order, and the job was simply never added to it.
    job_.reset();
    step("job_");
    apiJob_.reset(); // the same readback ring, the same order
    step("apiJob_");
    liveFrameCheck_.reset(); // ADR-3061: it waits on its maps in flight, so it goes while the device is here
    step("liveFrameCheck_");
    imgui_.reset();
    step("imgui_");
    // ADR-3072: a background open still preparing is cancelled and waited for (one step at most); it touches no
    // engine, but it uses the process's caches, which outlive this.
    prepare_.reset();
    studioPrepare_.reset();
    studioOpenThen_ = nullptr;
    retiredPrepares_.clear();
    step("prepares");
    edits_.attach(nullptr);
    takes_.reset(); // a take being recorded is ended and kept while its engine is there
    watching_.reset();
    engine_.reset();
    step("engine_");
    renderer_.reset();
    step("renderer_");
    // ADR-2165: the host owns the device and the shaders now, and goes where they went: after everything built
    // from them, before the window. Its jobs (and their RenderJobs' readback rings) go before its device.
    shaders_ = nullptr;
    context_ = nullptr;
    gpu_ = nullptr;
    host_.reset();
    step("host_");
    window_.reset();
    step("window_");
}

namespace {
// The app's own content (its examples, its looks, and its source tree's assets/ in a development build), absolute and normal: the
// person's session reads it; Studio's agents are offered none of it (ADR-3101 amendment).
std::vector<std::filesystem::path> appContentFolders(const std::filesystem::path& executablePath) {
    std::vector<std::filesystem::path> folders = exampleSearchDirs(executablePath);
    folders.push_back(executablePath.parent_path() / ".." / "Resources" / "assets"); // the app bundle's library
    for (const std::filesystem::path& looks : lookSearchDirs(executablePath)) {
        folders.push_back(looks);
    }
#ifdef AVGEN_SOURCE_DIR // ADR-2160: a package build has no source tree to read assets from
    folders.push_back(std::filesystem::path(AVGEN_SOURCE_DIR) / "assets");
#endif
    for (std::filesystem::path& folder : folders) {
        std::error_code ec;
        folder = std::filesystem::absolute(folder, ec).lexically_normal();
    }
    return folders;
}
} // namespace

void Application::initControlPlane(api::SessionOptions session) {
    if (auto loaded = AppSettings::load(settingsPath_); !loaded) {
        log::warn("settings: {}", loaded.error().message);
    } else {
        settings_ = std::move(*loaded);
    }
    if (imgui_) { // made before the settings were read; a headless run has none
        imgui_->applyTheme(settings_.appearance);
    }
    // ADR-2153: the assistant is a client of an `api::Session`, with permissions fixed here. The open
    // project's folder is readable and writable whichever project is open (owner decision 1), so a
    // project opened after this -- File > Open, a recent file, `project.open` -- needs no refresh.
    // ADR-2320 (E39): the assistant is a `StudioAgent` session and never holds live control; the editor's ADR-2133
    // decision is recorded in the operator session's permissions (initOperatorSession), the person's.
    session.permissions.liveControl = false;
    ai_ = std::make_unique<ai::ControlPlane>(*host_, jobs_.get(), std::move(session)); // ADR-2165: Studio's host
    // ADR-2154: Studio's loop honours both parked clocks; a headless run's fixed-step loop only its own.
    if (engine_->mode() == EngineMode::Live) {
        ai_->host().local().setOfferedTimePolicies({TimePolicy::StoppedAmbient, TimePolicy::StoppedFrozen});
    }
    // ADR-101: an assistant's edit lands in the same history as a person's, so Cmd+Z takes back
    // "the last thing that happened" rather than "the last thing *I* did". The snapshot sink stays
    // underneath -- it is what makes a task abortable, which is a different promise from undoable.
    aiEditSink_ = std::make_unique<EditHistoryTransactionSink>(*engine_, edits_,
                                                               ai_->transactionSink());
    aiEditSink_->setAuthor("Claude"); // ADR-2410: the History tab says who made an entry
    aiEditSink_->setOrganise(true);   // ADR-2973: the assistant organises the tracks it adds, as an entry of its own
    ai_->setTransactionSink(aiEditSink_.get());
    // ADR-1106/1113: the performance tools run this executable's --live-profile on a scratch copy. Installed in every
    // session (a headless --ai-script run too), so the tools are reachable wherever the control plane is.
    ai_->setProfileHook(makeProfileHook(executablePath_, std::filesystem::temp_directory_path() / "avgen-liveprofile", profilePause_));
    // U-20: the assistant is Claude Code, which reaches this engine through the attach endpoint and the relay this
    // executable runs (`avgen mcp --attach`).
    {
        // Absolute: Claude Code starts the relay from the project folder, not from here.
        std::error_code ec;
        ai_->setRelay(std::filesystem::absolute(executablePath_, ec).lexically_normal(), {"mcp", "--attach"});
        // ADR-2452: Studio's skills, found beside the app (never a path baked into a tracked file).
        ai_->setStudioPluginDir(ai::studioPluginDir(executablePath_));
    }
    applyClaudeSettings();
    if (!ai_->configured()) {
        // Not an error: no Claude account is the ordinary state (ADR-065), and saying so at info level is the
        // difference between a feature that is off and a feature that is broken.
        log::info("ai: {}", ai_->unconfiguredReason());
    }
}

void Application::applyClaudeSettings() {
    if (ai_ == nullptr) {
        return;
    }
    // U-20 (ADR-2322): the assistant runs on the active account of Studio's Claude accounts (ADR-2298): that account's
    // own CLAUDE_CONFIG_DIR under the preferences, made and signed in by ClaudeAccounts. This only points the plane at
    // it. Never the Mac's default ~/.claude login, and never a credential. Called again whenever the settings are
    // saved, so a switch of account applies to the next message.
    const claude::ClaudeSettings& c = settings_.claude;
    const std::filesystem::path prefs = platform::preferencesDirectory();
    ai::ClaudeSetup setup;
    const char* path = std::getenv("PATH");
    const char* home = std::getenv("HOME");
    setup.executable = claude::locateClaude(c.executable, path != nullptr ? path : "",
                                            home != nullptr ? std::filesystem::path(home) : std::filesystem::path{})
                           .path;
    if (!c.activeAccount.empty() && c.find(c.activeAccount) != nullptr && !prefs.empty()) {
        const std::filesystem::path folder = claude::accountDir(prefs, c.activeAccount);
        std::error_code ec;
        if (std::filesystem::is_directory(folder, ec)) {
            setup.configDir = folder;
            setup.account = c.activeAccount;
        }
    }
    if (!prefs.empty()) {
        setup.transcriptsDir = claude::transcriptsDir(prefs);
        setup.usageDir = claude::claudeRoot(prefs) / "usage"; // the usage meter's source, one file per account
    }
    setup.model = c.model;
    setup.effort = c.effort;
    {
        // ADR-2419: the art agent's Blender lane. Found here (Settings > Art programs, then the usual places) and never
        // installed; without Blender or blender-mcp the art agent has no Blender tools and the lane's status says why.
        ai::ArtLaneConfig art;
        art.blender = ai::locateBlender(c.agents.blender, path != nullptr ? path : "");
        art.blenderMcp = ai::locateBlenderMcp(c.agents.blenderMcp, path != nullptr ? path : "",
                                              home != nullptr ? std::filesystem::path(home) : std::filesystem::path{});
        art.home = home != nullptr ? std::filesystem::path(home) : std::filesystem::path{};
        std::error_code ec;
        art.tempParent = std::filesystem::temp_directory_path(ec);
        // ADR-3092: Houdini's hython (Settings, else the Launcher's default install). Its licence is read once, in the
        // background, by a short sandboxed run; Studio never signs in, installs or licenses it.
        art.houdini.hython = ai::locateHython(c.agents.houdini);
        art.houdini.home = art.home;
        art.houdini.tempParent = art.tempParent;
        // ADR-3093: Substance 3D Designer's command-line tools, and the materials Substance 3D Painter installs (read in
        // place). Neither is ever installed by Studio; without Designer the art agent has no designer tools.
        art.designer.app = ai::locateDesigner(c.agents.designer);
        art.designer.painterAssets = ai::locatePainterAssets({});
        // ADR-3130: Substance 3D Painter, started per job, the person's files closed to it, driven only by Studio's fixed steps.
        art.painter.app = ai::locatePainter(c.agents.painter);
        art.painter.vramBudgetMb = c.agents.painterVramMb;
        // The person's own folder of Substance materials (Settings > Art programs > Material library): read in place.
        art.materialLibrary = c.agents.materialLibrary;
        // ADR-3131: Substance 3D Sampler, a normal launch with its network denied and the person's files closed, Studio's fixed job only.
        art.sampler.app = ai::locateSampler({});
        ai_->setArtLane(std::move(art));
        if (const ai::ArtLaneStatus lane = ai_->artLaneStatus(); !lane.available) {
            log::info("ai: the art agent has no Blender tools: {}", lane.reason);
        }
    }
    // ADR-3296: the reader of filmed takes, once a person agreed to its licences there.
    footage::setReaderFolder(c.agents.filmReaderAgreed ? std::filesystem::path(c.agents.filmReader) : std::filesystem::path{});
    // ADR-2451: Settings > Agents: each delegated agent's switch, model and effort, and how many run at once.
    ai_->setAgents(ai::AgentPlan{{c.agents.engine.enabled, c.agents.engine.model, c.agents.engine.effort},
                                 {c.agents.art.enabled, c.agents.art.model, c.agents.art.effort},
                                 c.agents.atOnce,
                                 {c.agents.reviewer.enabled, c.agents.reviewer.model, c.agents.reviewer.effort}});
    // ADR-3085: Settings > Folders and files (~/Documents/AV Gen by default), and the places that stay closed whatever
    // it says, worked out from this process's homes, the preferences folder and the art lane's temporary folder.
    ai_->setReadableFolders(c.readableFolders, ai::currentFileAccessEnv(prefs));
    if (ai::ClaudeSetup now = ai_->claude(); now.executable.filename() == "avgen_fake_claude") {
        // An --ai-script run keeps its stand-in (and its account and folders), but the model and effort chosen in
        // Settings reach it as they reach Claude Code: the next message launches it with them (ADR-3082).
        now.model = setup.model;
        now.effort = setup.effort;
        ai_->setClaude(std::move(now));
        return;
    }
    ai_->setClaude(std::move(setup));
    applyGeminiSettings();
}

void Application::applyGeminiSettings() {
    // ADR-3400: the other assistant, through the person's own Antigravity CLI. Nothing is started here.
    const gemini::GeminiSettings& g = settings_.gemini;
    const std::filesystem::path prefs = platform::preferencesDirectory();
    const char* path = std::getenv("PATH");
    const char* home = std::getenv("HOME");
    ai::GeminiSetup setup;
    setup.home = home != nullptr ? std::filesystem::path(home) : std::filesystem::path{};
    setup.executable = gemini::locateAgy(g.executable, path != nullptr ? path : "", setup.home).path;
    setup.model = g.model;
    setup.effort = g.effort;
    setup.agents = ai::AgentPlan{{g.engine.enabled, g.engine.model, g.engine.effort},
                                 {g.art.enabled, g.art.model, g.art.effort},
                                 g.atOnce,
                                 {g.reviewer.enabled, g.reviewer.model, g.reviewer.effort}};
    if (!prefs.empty()) {
        setup.usageDir = prefs / "gemini" / "usage";
    }
    ai_->setGemini(std::move(setup));
    if (const std::optional<ai::AssistantKind> kind = chosenAssistant()) {
        (void)ai_->setAssistant(*kind); // refused while a request runs: it stays as it is
    }
    if (aiEditSink_ != nullptr) {
        aiEditSink_->setAuthor(ai::assistantWords(ai_->assistant()).name); // ADR-2410: the History tab says who made an entry
    }
}

std::optional<ai::AssistantKind> Application::chosenAssistant() {
    if (!settings_.assistant.empty()) {
        return ai::assistantKindOf(settings_.assistant);
    }
    // A session with preferences of its own (a test, a capture) is nobody's first run.
    const char* own = std::getenv("AVGEN_PREFS_DIR");
    if ((own != nullptr && *own != '\0') || (ai_ != nullptr && ai_->claude().executable.filename() == "avgen_fake_claude")) {
        return ai::AssistantKind::Claude;
    }
    if (!installerAnswer_) {
        const char* home = std::getenv("HOME");
        installerAnswer_ = gemini::installerAnswer(home != nullptr ? std::filesystem::path(home) : std::filesystem::path{});
    }
    return gemini::firstAssistant(*installerAnswer_, !settings_.claude.accounts.empty(), ai_ != nullptr && !ai_->gemini().executable.empty());
}

std::string Application::chooseAssistant(ai::AssistantKind kind) {
    if (ai_ == nullptr) {
        return "This session has no assistant.";
    }
    if (!ai_->setAssistant(kind)) {
        return "A request is running. Let it finish or stop it first.";
    }
    settings_.assistant = ai::assistantWords(kind).id;
    saveSettings();
    return {};
}

void Application::initOperatorSession(const std::vector<std::filesystem::path>& readRoots) {
    // ADR-2268 (decision O1): the person's session, beside the assistant's, on the same host and the same history.
    // Writes: the open project's folder, and each folder the person chooses for a new project (the grant, ADR-2662).
    // There is no default projects folder (ADR-2660).
    ui::session::OperatorRoots roots;
    roots.readRoots = readRoots;
    roots.liveControl = liveControlAllowed_;
    // ADR-2364: the store first, whatever happens to the session below. It holds THE selection, which the control
    // panel's world editor (made after this, with the window) binds to by reference.
    store_ = std::make_unique<ui::studio::StudioStore>();
    auto made = ui::session::OperatorSession::create(*host_, *engine_, edits_, ui::session::operatorSessionOptions(roots));
    if (!made) {
        log::error("studio: no operator session: {}", made.error().message);
        return;
    }
    operator_ = std::move(*made);
    operatorClient_ = std::make_unique<ui::session::SessionClient>(operator_->session());
    operatorPoller_ = std::make_unique<ui::session::InfoPoller>(*operatorClient_);
    store_->availability = ui::session::AvailabilityCache(operator_->session());
    jobFeed_.add(ui::session::sessionJobSource(ui::session::JobOrigin::Operator, "You", operator_->session()));
    if (ai_ != nullptr) {
        jobFeed_.add(ui::session::sessionJobSource(ui::session::JobOrigin::Assistant, "Assistant", ai_->session()));
    }
    apiLevel_ = ui::session::checkApiLevel(api::kApiLevel);
    if (!apiLevel_.accepted) {
        log::error("studio: {}", apiLevel_.message);
    }
    if (const auto missing = ui::session::unsupportedTools(operator_->session()); !missing.empty()) {
        log::error("studio: {} tool id(s) the UI names are not in this engine's registry (first: {})", missing.size(),
                   missing.front());
    }
    log::info("studio: operator session '{}' ready", ui::session::kOperatorClientName);
}

void Application::serviceOperatorSession() {
    if (operatorClient_ == nullptr || store_ == nullptr) {
        return;
    }
    operatorClient_->beginFrame();
    const bool polled = operatorPoller_->tick(std::chrono::steady_clock::now(), store_->jobs.unfinished > 0);
    if (polled && operatorPoller_->latest()) {
        (void)store_->applyInfo(*operatorPoller_->latest());
    }
    // The info view trails a show's start and end by up to a poll period; a save pressed in that gap would be
    // refused for a show that has already stopped. The engine's own answer corrects the view at once.
    if (operatorPoller_->latest() &&
        operatorPoller_->correctShowActive((host_ != nullptr ? host_->local().showState() : currentShowState()).active)) {
        (void)store_->applyInfo(*operatorPoller_->latest());
    }
    engine_->noteShowState(store_->show.active || store_->show.performanceMode); // ADR-3356: no kept copy beside a show
    (void)store_->noteEngineGeneration(engine_->projectGeneration());
    (void)store_->syncSelection(); // ADR-2364: last frame's direct writes (the pick, the editor, an undo)
    if (jobFeed_.refresh(/*relistAll=*/polled)) {
        store_->applyJobs(jobFeed_);
    }
}

// ---- the Studio shell (ADR-2293, ADR-2294) ---------------------------------------------------------------------------

void Application::initStudioShell() {
    if (panel_ == nullptr || store_ == nullptr || operator_ == nullptr) {
        return;
    }
    if (auto r = ui::shell::registerStudioCommands(commands_); !r) {
        log::error("studio: the command table is inconsistent: {}", r.error().message);
    }
    // C1: the one-writer guard's gate, read from the live agents slice on every ask.
    edits_.setWriteGate([store = store_.get()] { return ui::studio::writerRefusal(store->agents); });
    if (operatorClient_ != nullptr) {
        operatorClient_->setWriteGate([store = store_.get()] { return ui::studio::writerRefusal(store->agents); });
    }
    panel_->contributeCommands(commands_, *engine_);
    // G-9: the Camera menu's two survivors of the Cameras and Auto-director panels, and File > Auto-director settings,
    // which now opens Edit on the camera's Direction rows.
    commands_.rebind(
        "camera.add_camera",
        [this] {
            if (inspect_ != nullptr) {
                inspect_->addCameraAtViewpoint();
            }
        },
        [this] {
            if (engine_ == nullptr || engine_->composition() == nullptr || store_ == nullptr || !store_->session.projectOpen()) {
                return ui::session::Gate{ui::session::GateState::Disabled, "Open a project with a scene first", {}};
            }
            return store_->availability.gate(ui::session::tool::camera_add);
        });
    commands_.rebind(
        "camera.discard_cut", [this] { askDiscardCut_ = true; },
        [this] {
            const bool haveCut = engine_ != nullptr && (engine_->directorParked() || engine_->timeline().isAutomated("camera/position") ||
                                                       !engine_->shotSpans().empty());
            return haveCut && panel_->onDiscardDirectorsCut
                       ? ui::session::Gate::ok()
                       : ui::session::Gate{ui::session::GateState::Disabled, "There is no director's cut to discard", {}};
        });
    commands_.rebind(
        "file.auto_director_settings", [this] { openInInspect(ui::edit::editorFor("project", "/autoDirector")); },
        [this] {
            return edit_ != nullptr ? ui::session::Gate::ok()
                                    : ui::session::Gate{ui::session::GateState::Hidden, "no editor", {}};
        });
    // A legacy panel, the Help panel or the Advanced layout was asked for: show Advanced (scratch when no project).
    panel_->onRevealAdvanced = [this] {
        if (!store_->setWorkspace(ui::shell::WorkspaceId::Advanced) && !store_->session.projectOpen()) {
            store_->setScratch(true);
            (void)store_->setWorkspace(ui::shell::WorkspaceId::Advanced);
        }
    };
    for (const ui::shell::WorkspaceDef& w : ui::shell::workspaces()) {
        if (w.kind != ui::shell::WorkspaceKind::Workspace) {
            continue;
        }
        const ui::shell::WorkspaceId id = w.id;
        commands_.rebind(
            ui::shell::workspaceCommandId(w.key), [this, id] { (void)store_->setWorkspace(id); },
            [this, id] {
                ui::shell::WorkspaceContext ctx;
                ctx.projectOpen = store_->session.projectOpen() || store_->workspace.scratch;
                ctx.showActive = store_->show.active;
                ctx.manualOnly = store_->prefs.manualOnly;
                const ui::shell::WorkspaceAvailability a = ui::shell::workspaceAvailability(id, ctx);
                if (!a.visible) {
                    return ui::session::Gate{ui::session::GateState::Hidden, a.reason, {}};
                }
                return a.enabled ? ui::session::Gate::ok()
                                 : ui::session::Gate{ui::session::GateState::Disabled, a.reason, {}};
            });
        if (ui::shell::Command* c = const_cast<ui::shell::Command*>(commands_.find(ui::shell::workspaceCommandId(w.key)));
            c != nullptr) {
            c->checked = [this, id] { return store_->workspace.current == id; };
        }
    }
    // ADR-2278 (A2): the Create workspace and its commands.
    create_ = std::make_unique<ui::workspace::CreateWorkspace>(
        app::journalRunToken(std::chrono::system_clock::now(), static_cast<long>(::getpid())));
    create_->plane = ai_.get();
    create_->edits = &edits_;
    create_->store = store_.get();
    create_->commands = &commands_;
    create_->gates = [this] { return shellHost().gates; };
    create_->openSettings = [this] {
        panel_->settings.show(ui::SettingsPanel::Section::Assistant); // where to sign in, in the shell's Settings
        shell_.openSettings();
    };
    create_->client = operatorClient_.get(); // C0.3: `output.list` for the Results
    create_->nodeExists = [this](const std::string& node) {
        const scene::Composition* comp = engine_ != nullptr ? engine_->composition() : nullptr;
        return comp != nullptr && comp->findNode(node) != nullptr;
    };
    create_->nodeIndex = [this](const std::string& node) -> std::optional<std::size_t> {
        if (inspect_ == nullptr) {
            return std::nullopt;
        }
        const auto& nodes = inspect_->model().summary().nodes;
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            if (nodes[i].name == node) {
                return i;
            }
        }
        return std::nullopt;
    };
    create_->sceneMode = [this] {
        return store_ != nullptr && store_->workspace.current == ui::shell::WorkspaceId::Inspect;
    };
    create_->hideMarks = [this] { return panel_ != nullptr && panel_->editor.cleanView; };
    create_->sceneAt = [this](double u, double v) { return sceneHitAt(u, v); };
    create_->sceneProject = [this](const std::array<double, 3>& w) { return sceneProject(w); };
    create_->frameScene = [this](const std::array<double, 3>& w, const std::string& node) { frameScenePlace(w, node); };
    create_->openInInspect = [this](const ui::edit::EditorTarget& target) { openInInspect(target); };
    create_->revealNode = [this](const std::string& node) {
        if (inspect_ != nullptr) {
            inspect_->revealNode(node); // selects through the store, then switches to Inspect
        }
    };
    // C1 notes (ADR-2277 amendment): a note's node opens in Inspect through D1's `openNote` (ADR-2368); a note's moment moves
    // the transport; the viewport pick answers which node a pin is on without touching the selection.
    create_->reveal = [this](const std::filesystem::path& file) {
        // The same as Inspect's reveal. A capture or a script only logs it.
        log::info("create: reveal {}", file.string());
        if (!options_.captureUi && options_.uiScript.empty()) {
            revealFile(file);
        }
    };
    create_->openNote = [this](const std::string& node) {
        if (inspect_ != nullptr) {
            inspect_->openNote({node});
        }
    };
    create_->seekTo = [this](double seconds) {
        if (engine_ != nullptr) {
            engine_->seekSeconds(seconds);
        }
    };
    create_->playhead = [this] { return engine_ != nullptr ? engine_->playheadSeconds() : 0.0; };
    create_->selectedNode = [this] {
        const ui::SelectionRef& ref = store_->workspace.project.selection.primaryRef();
        return ref.kind == ui::SelectionRef::Kind::Node ? ref.name : std::string{};
    };
    create_->pickFiles = [this](std::function<void(std::vector<std::string>)> done) {
        window_->openFilesDialog(std::move(done));
    };
    create_->pickViewport = [this](double u, double v) {
        viewportPickPixel_ = glm::uvec2(static_cast<std::uint32_t>(std::clamp(u, 0.0, 1.0) * std::max(renderWidth_, 1u)),
                                        static_cast<std::uint32_t>(std::clamp(v, 0.0, 1.0) * std::max(renderHeight_, 1u)));
        viewportPickPixel_ = glm::min(viewportPickPixel_, glm::uvec2(std::max(renderWidth_, 1u) - 1, std::max(renderHeight_, 1u) - 1));
        viewportPickForNote_ = true;
        viewportPickPending_ = true;
    };
    // C0.3: the Claude accounts (C0.1) for the limit banner, and choosing one there as the account menu does.
    create_->accounts = [this] {
        std::vector<ui::workspace::AccountChoice> out;
        if (claudeAccounts_ != nullptr) {
            for (const claude::AccountRecord& a : claudeAccounts_->settings().accounts) {
                out.push_back({a.id, a.label, claudeAccounts_->status(a.id).state == claude::AccountState::SignedIn,
                               a.id == claudeAccounts_->settings().activeAccount});
            }
        }
        return out;
    };
    create_->chooseAccount = [this](const std::string& id) {
        if (claudeAccounts_ == nullptr || !claudeAccounts_->setActive(id)) {
            return false;
        }
        saveSettings();
        return true;
    };
    create_->assistantFacts = [this] {
        ui::workspace::AssistantFacts f;
        f.ask = !chosenAssistant();
        f.claudeToo = !settings_.claude.accounts.empty();
        if (gemini_ != nullptr) {
            f.problem = gemini_->problem();
            f.canSignIn = gemini_->state() == gemini::GeminiAccount::SignIn::SignedOut;
        }
        return f;
    };
    create_->chooseAssistant = [this](ai::AssistantKind kind) { return chooseAssistant(kind); };
    create_->signInGemini = [this] {
        if (gemini_ == nullptr) {
            return;
        }
        if (const auto r = gemini_->signIn(); !r) {
            log::warn("gemini: {}", r.error().message);
        }
    };
    create_->agentAccess = [this] { return agentAccess(); };
    create_->importOutside = [this] {
        if (projectUi_ != nullptr) {
            (void)projectUi_->importOutside({});
        }
    };
    create_->renderWidth = [this] { return engine_ != nullptr ? static_cast<int>(engine_->renderSettings().width) : 0; };
    create_->worldGeneration = [this] { return engine_ != nullptr ? engine_->projectGeneration() : 0; };
    create_->registerCommands();
    // ADR-3423: the message box takes pictures from the clipboard, by Cmd+V and by Edit > Paste.
#ifdef __APPLE__
    pasteboard_ = platform::systemPasteboard();
#endif
    create_->pasteboard = pasteboard_.get();
    if (const ui::shell::Command* paste = commands_.find("edit.paste"); paste != nullptr) {
        const std::function<void()> objects = paste->run;
        const std::function<ui::session::Gate()> gate = paste->gate;
        const auto inCreate = [this] {
            return store_->workspace.current == ui::shell::WorkspaceId::Create && create_->canAttach();
        };
        (void)commands_.rebind("edit.paste", [this, objects, gate, inCreate] {
            if (inCreate() && create_->pasteFromMenu()) {
                return;
            }
            if (objects && (!gate || gate().enabled())) {
                objects();
            }
        }, [gate, inCreate] {
            // The clipboard is not read to say whether the item is enabled: only when it is chosen.
            return inCreate() || !gate ? ui::session::Gate::ok() : gate();
        });
    }
    initInspectWorkspace();
    initRenderWorkspace();
    initInspectEditor();
    initPerformWorkspace();
    initShowSetup();
    commands_.rebind(ui::shell::cmd::kGoTo, [this] { shell_.openPalette(); });
    commands_.rebind(ui::shell::cmd::kNotifications, [this] { shell_.toggleNotifications(); });
    commands_.rebind(ui::shell::cmd::kResetWorkspace, [this] { shell_.resetWorkspace(); });
    commands_.rebind(ui::shell::cmd::kSettings, [this] { shell_.openSettings(); });
    commands_.rebind(ui::shell::cmd::kAbout, [this] { about_.open(); });
    commands_.rebind(ui::shell::cmd::kWhatsNew,
                     [this] {
                         if (updates_ != nullptr && !updates_->ready().news.empty()) { // of the version that is waiting
                             whatsNew_.open(ui::shell::parseWhatsNew(updates_->ready().news), api::version().engine);
                             return;
                         }
                         whatsNew_.open(ui::shell::loadWhatsNew(executablePath_), versionBefore_);
                     });
    noticeNewVersion();
    initUpdates();
    commands_.rebind(ui::shell::cmd::kExit,
                     [this] { requestClose(ui::CloseIntent::Quit, [this] { quitting_ = true; }); });
    // The command line's workspace, for the first project to open (and scratch work in Advanced with none).
    std::string start = options_.startWorkspace;
    if (start.empty() && !options_.captureUiPanels.empty()) {
        start = "advanced"; // a capture of legacy panels photographs them where they live
    }
    if (!start.empty()) {
        if (const ui::shell::WorkspaceDef* w = ui::shell::findWorkspace(start)) {
            shell_.pendingLanding = w->id;
        }
    }
    // Work that has no project file but is real: a command-line audio, scene or ui-script run, or a start in Advanced.
    // ADR-2520: the journey demo starts at Home, as a person does.
    const auto demoArms = parseUiScript(options_.uiScript);
    // ADR-2690: so does the E2E suite (its startup tests are about Home).
    const bool journey = demoArms && (has(*demoArms, UiScriptArm::Journey) || has(*demoArms, UiScriptArm::E2E));
    if (!options_.project &&
        (options_.audio || options_.scene || (!options_.uiScript.empty() && !journey) || start == "advanced")) {
        store_->setScratch(true);
    }
}

// ---- the Inspect workspace (ADR-2365..2368; plan section 5.3, A3) --------------------------------------------------

void Application::initInspectWorkspace() {
    if (operatorClient_ == nullptr || store_ == nullptr || panel_ == nullptr) {
        return;
    }
    inspect_ = std::make_unique<ui::inspect::InspectWorkspace>(*operatorClient_, *store_);
    initDraftControls();
    ui::inspect::InspectHost& h = inspect_->host;
    h.drawCanvas = [this](ImGuiID node, const std::function<bool(const ui::CanvasRect&)>& overlay) {
        panel_->cmdDragLooks = true; // ADR-2898: in Inspect, Cmd + left-drag is the camera's, not the editor's box
        panel_->drawInspectCanvas(*engine_, node, overlay);
    };
    // The viewpoint is Studio's own (ADR-391): no Session call, never camera.set.
    h.view = [this] { return viewportView_; };
    h.viewForced = [this] { return effectiveViewportView().showsFilm() && !viewportView_.showsFilm(); };
    h.rigs = [this] {
        std::vector<scene::CameraRig> rigs;
        if (const scene::Composition* comp = engine_->composition()) {
            rigs = comp->cameraDirection().cameras;
        }
        return rigs;
    };
    h.viewpoint = [this]() -> std::optional<std::pair<std::array<float, 3>, std::array<float, 3>>> {
        const scene::Composition* comp = engine_->composition();
        if (comp == nullptr) {
            return std::nullopt;
        }
        const scene::Camera& live = comp->scene().camera;
        return std::make_pair(std::array<float, 3>{live.position.x, live.position.y, live.position.z},
                              std::array<float, 3>{live.target.x, live.target.y, live.target.z});
    };
    h.setView = [this](scene::ViewportView view) {
        if (panel_->onViewportView) {
            panel_->onViewportView(view);
        }
    };
    h.cleanView = [this]() -> bool* { return panel_ != nullptr ? &panel_->editor.cleanView : nullptr; };
    h.gizmoMode = [this]() -> ui::GizmoMode* { return panel_ != nullptr ? &panel_->editor.gizmoMode : nullptr; };
    h.transportPlaying = [this] { return engine_ != nullptr && engine_->isPlaying(); };
    h.liveInputOpen = [this] { return engine_ != nullptr && engine_->hasLiveInput(); };
    h.frame = [this](bool all) {
        if (all) {
            frameAllRequested_ = true;
        } else {
            panel_->editPanel.frameSelectionRequested = true;
        }
    };
    if (ai_ != nullptr && create_ != nullptr) {
        h.askArtAgent = [this](const std::string& reference) {
            create_->compose(reference);
            (void)store_->setWorkspace(ui::shell::WorkspaceId::Create);
            log::info("inspect: ask the art agent about {}", reference);
        };
    }
    h.reveal = [this](const std::filesystem::path& file) {
        // A capture or a script only logs it: a gate must
        // not open Finder windows on the owner's desktop.
        log::info("inspect: reveal {}", file.string());
        if (!options_.captureUi && options_.uiScript.empty()) {
            revealFile(file);
        }
    };
    h.copy = [](const std::string& text) { ImGui::SetClipboardText(text.c_str()); };
    // C1: the pins and the Space gesture over the viewport (the notes are Create's; the picture is Inspect's).
    h.noteHere = [this](const ui::CanvasRect& image, float x, float y) { create_->notes().pinViewportAt(image, x, y); };
    h.notesOverlay = [this](const ui::CanvasRect& image) { return create_->notes().drawViewport(image); };
    h.canvasPixels = [this] { return std::pair<int, int>{static_cast<int>(renderWidth_), static_cast<int>(renderHeight_)}; };
}


// ---- the Draft view's controls (114 Phase D2; A3 section 4.4) -----------------------------------------------------

void Application::initDraftControls() {
    draft_ = std::make_unique<ui::draft::DraftControls>(*operatorClient_, *store_);
    inspect_->draft = draft_.get();
    ui::draft::DraftHost& h = draft_->model().host;
    // The view the person is looking at: the viewport's pose (the same one `render.capture camera: "viewport"` reads),
    // the revisions, the transport's time and the canvas.
    h.key = [this] {
        ui::draft::StillKey key;
        const CameraPose pose = viewportPose();
        for (int i = 0; i < 3; ++i) {
            key.eye[static_cast<std::size_t>(i)] = pose.eye[i];
            key.aim[static_cast<std::size_t>(i)] = pose.target[i];
        }
        key.fovDegrees = engine_ != nullptr ? glm::degrees(engine_->scene().camera.fovYRadians) : 0.0f;
        key.projectRevision = store_->session.revisions.project;
        key.sceneRevision = store_->session.revisions.scene;
        key.time = engine_ != nullptr ? engine_->playheadSeconds() : 0.0;
        key.canvasWidth = static_cast<int>(renderWidth_);
        key.canvasHeight = static_cast<int>(renderHeight_);
        key.draft = renderer_ != nullptr && renderer_->viewMode() == rendering::ViewMode::Draft;
        return key;
    };
    h.projectFolder = [this] { return std::filesystem::path(store_->session.project.folder); };
    h.openResults = [this] { (void)store_->setWorkspace(ui::shell::WorkspaceId::Create); };
    h.playing = [this] { return engine_ != nullptr && engine_->isPlaying(); };
    h.images = [this] { return viewerImageCache_.get(); };
}

bool Application::serviceWorldPrepare(bool watched, bool suspended) {
    constexpr int kWorldPrepStarts = 4;
    if (renderer_ == nullptr || engine_ == nullptr || store_ == nullptr || panel_ == nullptr) {
        return false;
    }
    const scene::Scene& scene = engine_->scene();
    WorldPrepareFacts f;
    f.prepared = renderer_->worldPrepared(scene);
    f.watched = watched;
    f.drawn = worldDrawnIdentity_ == scene.identity;
    f.returning = viewportWasUnwatched_;
    f.live = outputs_.openCount() > 0 || share_.isOpen() || projection_.active() || currentShowState().active ||
             store_->show.active || store_->show.performanceMode;
    f.suspended = suspended || profilePause_->running();
    f.working = (host_ != nullptr && (host_->jobInLoop() || host_->jobStats().running)) || (ai_ != nullptr && ai_->taskActive());
    f.capture = options_.captureUi.has_value();
    const ImGuiIO& io = ImGui::GetIO();
    f.input = io.MouseWheel != 0.0f || io.MouseWheelH != 0.0f || ImGui::IsAnyItemActive() || io.WantTextInput ||
              !io.InputQueueCharacters.empty();
    for (int b = 0; b < IM_ARRAYSIZE(io.MouseDown); ++b) {
        f.input = f.input || io.MouseDown[b];
    }
    WorldPrepRun& run = worldPrepRun_;
    if (run.identity != scene.identity) {
        run = {};
        run.identity = scene.identity;
        worldPrep_.reset(); // the last project's
    }
    if (run.starts > kWorldPrepStarts) {
        f.prepared = true; // it does not hold still: the next frame that shows it uploads it all, as before
    }
    // The picture of another scene is not this one's.
    panel_->worldPreparing = !f.prepared && !f.drawn && !f.live && !f.capture;
    const WorldPreparePlan plan = planWorldPrepare(f);
    // Nothing draws, so nothing else swaps compressed versions in for the RGBA8 an early click left behind.
    if (f.prepared && !watched && !f.live && !f.suspended && !f.input && !f.working) {
        renderer_->pollCompressedTextures(std::chrono::steady_clock::now() + kWorldPrepareAhead);
    }
    if (!plan.prepare) {
        return plan.holdWorld;
    }
    const auto start = std::chrono::steady_clock::now();
    const rendering::WorldPrep* const before = worldPrep_.get();
    const bool ready = renderer_->prepareWorld(scene, worldPrep_, start + plan.budget, plan.holdWorld);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (worldPrep_.get() != before) {
        if (run.starts++ == 0) {
            run.began = start;
        }
    }
    ++run.slices;
    run.spentMs += ms;
    run.longestMs = std::max(run.longestMs, ms);
    if (ready) {
        const rendering::WorldPrepStats stats = rendering::SceneRenderer::worldPrepStats(*worldPrep_);
        log::info("world prepared {}: {} texture(s), {:.0f} MB on the GPU, {} frame(s) over {:.0f} ms, {:.0f} ms of the "
                  "window's thread, longest {:.1f} ms",
                  watched ? "with the viewport waiting" : "ahead of the viewport", stats.uploaded,
                  static_cast<double>(stats.bytes) / (1024.0 * 1024.0), run.slices,
                  std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - run.began).count(),
                  run.spentMs, run.longestMs);
        worldPrep_.reset();
        panel_->worldPreparing = false;
        return false;
    }
    return plan.holdWorld;
}

bool Application::holdSceneFrame(double renderTime) {
    static const bool off = std::getenv("AVGEN_HELD_FRAME_OFF") != nullptr;
    if (off || renderer_ == nullptr || engine_ == nullptr || store_ == nullptr) {
        return false;
    }
    ui::draft::HeldFrameFacts f;
    f.draft = renderer_->viewMode() == rendering::ViewMode::Draft;
    f.parked = !engine_->isPlaying();
    f.frozen = engine_->timePolicy() == TimePolicy::StoppedFrozen;
    f.jobInLoop = host_ != nullptr && host_->jobInLoop();
    f.liveInput = engine_->hasLiveInput() || engine_->liveInputOn();
    const ImGuiIO& io = ImGui::GetIO();
    bool down = false;
    for (int b = 0; b < IM_ARRAYSIZE(io.MouseDown); ++b) {
        down = down || io.MouseDown[b];
    }
    f.pointerBusy = down || io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f || io.MouseWheel != 0.0f ||
                    io.MouseWheelH != 0.0f || ImGui::IsAnyItemActive() || !io.InputQueueCharacters.empty();
    for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END && !f.pointerBusy; ++k) {
        f.pointerBusy = ImGui::IsKeyDown(static_cast<ImGuiKey>(k));
    }
    const CameraPose pose = viewportPose();
    for (int i = 0; i < 3; ++i) {
        f.eye[static_cast<std::size_t>(i)] = pose.eye[i];
        f.aim[static_cast<std::size_t>(i)] = pose.target[i];
    }
    f.fovDegrees = glm::degrees(engine_->scene().camera.fovYRadians);
    const ProjectRevisions rev = engine_->revisions();
    f.projectRevision = rev.project;
    f.sceneRevision = rev.scene;
    f.selectionVersion = store_->workspace.project.selectionVersion;
    f.time = renderTime;
    f.canvasWidth = static_cast<int>(renderWidth_);
    f.canvasHeight = static_cast<int>(renderHeight_);
    // The view and the quality rung, which change the picture without a revision.
    const rendering::QualitySettings& q = renderer_->qualitySettings();
    f.viewVersion = heldFrameViewVersion_ * 1000003ULL + q.shadowResolution * 31ULL + q.cascadeCount * 7ULL +
                    static_cast<std::uint64_t>(q.drawDistanceScale * 1000.0f) + static_cast<std::uint64_t>(q.renderScale * 977.0f);
    // The inspection overlays queued this frame (lights, bounds, selection): a change in them is a change in the picture.
    f.debugVersion = renderer_->debugDraw().lineVertexCount() * 1000003ULL + renderer_->debugDraw().pointVertexCount();
    return heldFrame_.hold(f);
}

void Application::serviceDraftControls() {
    if (draft_ == nullptr || engine_ == nullptr) {
        return;
    }
    // A scrub: the transport's position jumped (not played). ADR-2235: the viewport has not pre-rolled the particles, so
    // the badge reads until playback has covered the longest particle lifetime.
    const double pos = engine_->playheadSeconds();
    const double dt = ImGui::GetIO().DeltaTime;
    if (std::fabs(pos - draftLastPosition_) > std::max(0.25, 4.0 * dt) && !engine_->isPlaying()) {
        double longest = 0.0;
        for (const scene::ParticleSystem& s : engine_->scene().particles) {
            if (s.enabled) {
                longest = std::max(longest, static_cast<double>(std::max(0.0f, s.lifetimeMax)));
            }
        }
        draft_->model().scrubbed(pos, longest);
    }
    draftLastPosition_ = pos;
    draft_->model().update(std::chrono::steady_clock::now(), dt);
}

// ---- the Perform workspace (ADR-2416; plan Phase F, F-3) ---------------------------------------------------------------

void Application::initPerformWorkspace() {
    if (operatorClient_ == nullptr || store_ == nullptr || panel_ == nullptr || host_ == nullptr) {
        return;
    }
    performController_ = std::make_unique<PerformController>(host_->local(), *store_);
    performerPort_ = std::make_unique<ui::studio::EnginePerformerPort>(
        *engine_, [this](float v) {
            settings_.live.smoothing = v;
            saveSettings();
        });
    perform_ = std::make_unique<ui::workspace::PerformWorkspace>(*operatorClient_, *store_, *performController_,
                                                                 *performerPort_);
    ui::workspace::PerformHost& h = perform_->host;
    h.modals = &shell_.modals();
    h.stopTask = [this](bool keep) { return ai_ != nullptr && ai_->stopCurrentTask(keep); };
    h.monitorInputs = [this] { return performMonitorInputs(); };
    h.songAnswer = [this] { return liveShow().songAnswer(); }; // ADR-3444
    h.answerSong = [this](bool liveInput) { liveShow().answer(liveInput); };
    h.liveRoom = [this](float w, float hgt) {
        const float scale = std::max(window_->pixelScale(), 1e-3f);
        performRoomPixels_ = {static_cast<std::uint32_t>(std::max(0.0f, w * scale)),
                              static_cast<std::uint32_t>(std::max(0.0f, hgt * scale))};
        performDrawing_ = true;
    };
    h.projecting = [this] { return projection_.active(); };
    h.canProject = [this] {
        return panel_ != nullptr && context_ != nullptr && shaders_ != nullptr && store_->session.projectOpen();
    };
    h.startProjection = [this] { startProjection(); };
    h.openingView = [this] {
        const ShowOpening::View v = opening_.view();
        return ui::workspace::OpeningView{v.preparing, v.done, v.total, v.text, v.warning};
    };
    h.toggleRecord = [this] { toggleRecording(); };
    h.recordFacts = [this] { return recordFacts(); };
    h.takes = takesHost();
    h.playRefusal = [this] { return takePlayRefusal(); };
    h.say = [this](const std::string& why) { panel_->setStatus(why); };
    commands_.rebind(
        ui::shell::cmd::kRecord, [this] { toggleRecording(); },
        [this] {
            return store_->show.performanceMode
                       ? ui::session::Gate::ok()
                       : ui::session::Gate{ui::session::GateState::Disabled, "Record in Perform", {}};
        });
    h.stopProjection = [this] { stopProjection(); };
    h.setRung = [this](std::size_t choice) {
        settings_.liveQualityPinned = ui::studio::rungFromChoice(choice);
        saveSettings(); // serviceLiveQuality applies it on the next frame
    };
    h.noteKept = [this] { engine_->noteAuthoredWriteWithoutUndo(); };
    // ADR-2425 (F-6): the set list's buttons are the person's own: the Button source, and nothing else reaches them.
    h.setList = [this] { return setListView(); };
    h.cue = [this](int index) { (void)cue(CueRequest{CueSource::Button, index}); };
    h.step = [this](int delta) {
        if (auto request = keyCue(delta, setList_.indexOf(engine_->projectPath()), static_cast<int>(setList_.size()),
                                  engine_->liveInputOn())) {
            request->source = CueSource::Button;
            (void)cue(*request);
        }
    };
    h.land = [this](const ui::shell::LandingContext& ctx) { return shell_.landing.land(ctx); };
    h.playingLine = [this] { return playingStatusLine(); }; // ADR-3342
    commands_.rebind(ui::shell::cmd::kPerform, [this] { perform_->requestGoLive(); });
}

// ---- Show setup (ADR-2426; plan Phase F, F-8) --------------------------------------------------------------------------

ui::workspace::SetupFacts Application::showSetupFacts() const {
    ui::workspace::SetupFacts f;
    f.projectOpen = store_ != nullptr && store_->session.projectOpen();
    f.liveEditor = engine_ != nullptr && engine_->mode() == EngineMode::Live;
    if (store_ != nullptr) {
        f.showActive = store_->show.active;
        f.performanceMode = store_->show.performanceMode;
        f.showReasons = store_->show.reasons;
    }
    f.outputsOpen = outputs_.openCount();
    f.shareOpen = share_.isOpen();
    f.projectionRunning = projection_.state() == Projection::State::Running;
    const ui::studio::SetListView view = setListView();
    f.setListEntries = view.rows.size();
    for (const ui::studio::SetListRow& row : view.rows) {
        if (row.status == kMissingText) {
            ++f.setListMissing;
        }
    }
    return f;
}

ui::workspace::TakesHost Application::takesHost() {
    ui::workspace::TakesHost h;
    h.takes = [this] { return takesList(); };
    h.renameTake = [this](const std::string& name, const std::string& to) {
        const auto r = take::renameTake(takesFolder() / name, to);
        takesShelf_.changed();
        return r ? std::string() : r.error().message;
    };
    h.trashTake = [this](const std::string& name) {
        const auto r = take::trashTake(takesFolder() / name, platform::moveToTrash);
        takesShelf_.changed();
        return r ? std::string() : r.error().message;
    };
    h.playTake = [this](const std::string& name) { return playTake(name); };
    h.renderTake = [this](const std::string& name) {
        if (render_ != nullptr && store_->setWorkspace(ui::shell::WorkspaceId::Render)) {
            render_->useTake(name);
        }
    };
    return h;
}

void Application::initShowSetup() {
    if (store_ == nullptr || panel_ == nullptr || engine_ == nullptr || perform_ == nullptr) {
        return;
    }
    setup_ = std::make_unique<ui::workspace::ShowSetupWorkspace>();
    ui::workspace::ShowSetupHost& h = setup_->host;
    h.facts = [this] { return showSetupFacts(); };
    h.refresh = [this] { panel_->refreshLiveDevices(); };
    h.drawSound = [this](bool locked) { panel_->drawLiveAudio(*engine_, locked); };
    h.drawControl = [this](bool locked) {
        panel_->drawLiveMidi(*engine_, locked);
        panel_->drawLiveTempoCard(*engine_, locked);
        panel_->drawLiveOsc(*engine_, locked);
    };
    h.drawProjection = [this](bool locked) { panel_->drawLiveProjection(locked); };
    h.drawOutputs = [this](bool locked) {
        panel_->drawOutputs(locked);
        panel_->drawShare(locked);
    };
    h.drawQuality = [this](bool locked) { panel_->drawLiveQuality(locked); };
    h.projecting = [this] { return panel_->projection.active; };
    h.startProjection = [this] {
        if (panel_->onStartProjection) {
            panel_->onStartProjection();
        }
    };
    h.stopProjection = [this] {
        if (panel_->onStopProjection) {
            panel_->onStopProjection();
        }
    };
    h.setList = [this] { return setListView(); };
    h.moveEntry = [this](std::size_t index, int delta) {
        if (setList_.move(index, delta) >= 0) {
            setListChanged();
        }
    };
    h.removeEntry = [this](std::size_t index) {
        if (setList_.remove(index)) {
            setListChanged();
        }
    };
    h.addOpenProject = [this] {
        if (engine_ != nullptr && setList_.add(engine_->projectPath())) {
            setListChanged();
        }
    };
    h.addFromFile = [this] {
        window_->openFileDialog(platform::Window::DialogKind::Any, [this](std::string path) {
            if (path.empty()) {
                return;
            }
            const auto file = package::projectFileOf(path);
            if (!file) {
                panel_->setStatus(file.error().message);
            } else if (setList_.add(*file)) {
                setListChanged();
            }
        });
    };
    static_cast<ui::workspace::TakesHost&>(h) = takesHost();
    h.goLive = [this] { perform_->requestGoLive(); };
    commands_.rebind(
        ui::shell::cmd::kShowSetup, [this] { (void)store_->setWorkspace(ui::shell::WorkspaceId::Setup); },
        [this] {
            ui::shell::WorkspaceContext ctx;
            ctx.projectOpen = store_->session.projectOpen();
            ctx.performanceMode = store_->show.performanceMode;
            const ui::shell::WorkspaceAvailability a =
                ui::shell::workspaceAvailability(ui::shell::WorkspaceId::Setup, ctx);
            return a.enabled ? ui::session::Gate::ok() : ui::session::Gate{ui::session::GateState::Disabled, a.reason, {}};
        });
}

bool Application::showInProgress() const {
    return store_ != nullptr && (store_->workspace.current == ui::shell::WorkspaceId::Perform ||
                                 store_->show.performanceMode);
}

void Application::servicePower() {
    if (!power_) {
        powerHost_ = platform::makePowerHost();
        power_ = std::make_unique<platform::PowerPolicy>(*powerHost_);
    }
    platform::PowerFacts facts;
    facts.show = showInProgress() || (host_ != nullptr ? host_->local().showState() : currentShowState()).active;
    const std::shared_ptr<ai::AgentTask> task = ai_ != nullptr ? ai_->currentTask() : nullptr;
    // A request waiting for the person (a plan to approve, a sign-in, a show) is not work.
    const bool asking = task != nullptr && !task->finished() && task->state() != ai::TaskState::AwaitingApproval &&
                        task->state() != ai::TaskState::Paused && task->state() != ai::TaskState::Held;
    facts.working = asking || stillsBusy_ || (host_ != nullptr && host_->hasJobs());
    facts.played = engine_ != nullptr ? engine_->control().personMessages() : 0;
    facts.seconds = static_cast<double>(SDL_GetTicksNS()) / 1.0e9;
    power_->update(facts);
}

namespace {
// How long this process's threads, together, have been ready to run and had no processor (AVGEN_SLOW_FRAME_MS).
double processorWaitMs() {
#ifdef __APPLE__
    rusage_info_v4 info{};
    if (proc_pid_rusage(getpid(), RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&info)) == 0) {
        static const double toMs = [] {
            mach_timebase_info_data_t base{};
            mach_timebase_info(&base);
            return static_cast<double>(base.numer) / static_cast<double>(base.denom) / 1.0e6;
        }();
        return static_cast<double>(info.ri_runnable_time) * toMs;
    }
#endif
    return 0.0;
}
} // namespace

void Application::notePictures(double turnMs, double refreshHz) {
    // Both are asked every frame, so the one not measured does not hand over a stale list when it becomes the one.
    const Output* projection = outputs_.find(kProjectionOutputName);
    auto times = projection != nullptr ? projection->takeShownTimes() : std::nullopt;
    platform::PresentTimes* editor = window_ != nullptr ? window_->presentTimes() : nullptr;
    auto editorTimes = editor != nullptr ? std::optional(editor->take()) : std::nullopt;
    const bool projecting = projection != nullptr && projection->open();
    if (!projecting) {
        times = std::move(editorTimes);
    }
    const char* window = projecting ? "projection" : "editor";
    if (pictures_.window != window) {
        pictureEvenness_.begin();
        pictures_ = {};
        pictures_.window = window;
        pictureCountsFrom_ = {}; // a projection's window is new; the editor's has counted all along
        if (!projecting && editor != nullptr) {
            pictureCountsFrom_ = editor->counts();
        }
    }
    {
        const platform::Window* seen = projecting ? projection->window() : window_.get();
        const platform::PresentTimes* asked = seen != nullptr ? seen->presentTimes() : nullptr;
        PictureHandover& h = pictures_.handover;
        h.supported = asked != nullptr;
        h.covered = seen != nullptr && seen->covered();
        const auto now = asked != nullptr ? asked->counts() : pictureCountsFrom_;
        h.given = now.given - pictureCountsFrom_.given;
        h.reported = now.reported - pictureCountsFrom_.reported;
        h.neverShown = now.neverShown - pictureCountsFrom_.neverShown;
    }
    learnPresentLimit(projecting ? projection->window() : window_.get(),
                      times ? *times : std::vector<platform::PresentTimes::Shown>{}, refreshHz);
    shownTimes_.clear();
    if (times) {
        for (const auto& shown : *times) {
            shownTimes_.push_back(shown.seconds);
        }
    }
    pictureTurnMs_ = turnMs;
    pictureRefreshMs_ = refreshHz > 0.0 ? 1000.0 / refreshHz : 0.0;
    if (shownTimes_.empty()) {
        return;
    }
    pictureEvenness_.shown(shownTimes_, pictureTurnMs_, pictureRefreshMs_);
    pictures_.total = pictureEvenness_.total();
    pictures_.recent = pictureEvenness_.recent();
    pictures_.turnMs = pictureEvenness_.turnMs();
    pictures_.neverShownInARow = pictureEvenness_.neverShownInARow();
    pictures_.measured = pictures_.total.pictures > 0;
}

void Application::learnPresentLimit(const platform::Window* seen,
                                    const std::vector<platform::PresentTimes::Shown>& shown, double refreshHz) {
    const auto finished = renderer_->timeline().takeFinished();
    const platform::PresentTimes* times = seen != nullptr ? seen->presentTimes() : nullptr;
    const std::uint64_t given = times != nullptr ? times->counts().given : 0;
    const bool fullscreen = seen != nullptr && seen->fullscreen();
    if (times != limitFor_.times || refreshHz != limitFor_.refreshHz || vsyncDisplayIndex_ != limitFor_.display ||
        fullscreen != limitFor_.fullscreen || given < limitFor_.given) {
        presentLimit_.reset();
        limitFor_ = {.times = times,
                     .refreshHz = refreshHz,
                     .display = vsyncDisplayIndex_,
                     .fullscreen = fullscreen,
                     .given = given};
        return; // this frame's picture may still have been the old window's
    }
    if (times == nullptr || !(refreshHz > 0.0)) {
        return;
    }
    if (given > limitFor_.given) {
        presentLimit_.drew(liveFrame_, given, liveSubmittedMs_);
        limitFor_.given = given;
    }
    for (const auto& f : finished) {
        presentLimit_.finished(f.frame, f.gpuMs);
    }
    for (const auto& s : shown) {
        presentLimit_.shown(s.number, s.seconds * 1.0e3, 1000.0 / refreshHz);
    }
    if (std::abs(presentLimit_.limitMs() - limitFor_.saidMs) >= 1.0) {
        limitFor_.saidMs = presentLimit_.limitMs();
        log::info("frame pacing: this display shows a picture at a refresh when it is finished {:.1f} ms before it",
                  limitFor_.saidMs);
    }
}

ui::studio::MonitorInputs Application::performMonitorInputs() {
    ui::studio::MonitorInputs in;
    const auto& q = panel_->liveQuality;
    in.frameIntervalMs = performFrameMs_;
    in.gpuFrameMs = performGpuMs_;
    in.cpuFrameMs = performCpuMs_;
    in.targetFps = q.targetFps;
    in.frameBudgetMs = q.targetFrameMs;
    in.medianFrameMs = panel_->perfInsight.medianFrameMs;
    in.controllerMissedDeadlines = autoResolution_.stats().missedDeadlines;
    in.pictures = pictures_;
    in.rung.available = q.available;
    in.rung.automatic = q.automatic;
    in.rung.level = q.level;
    in.rung.budgetMs = q.budgetMs;
    in.rung.gpuMs = q.gpuMs;
    in.rung.cpuMs = q.cpuMs;
    in.rung.paced = q.paced;
    in.rung.recentMisses = q.recentMisses;
    in.rung.atBottom = q.atBottom;
    in.rung.unsustainable = q.unsustainable;
    in.rung.fromCommandLine = q.qualityFromCommandLine;
    in.rung.lastDrop = q.lastDrop;
    auto& hub = engine_->control();
    const auto hubStatus = hub.status();
    const auto live = engine_->liveSonicStatus();
    in.live.midiOpen = hubStatus.midiOpen;
    in.live.midiSource =
        hub.midiFilter() == "*" || hubStatus.midiChosenAbsent ? std::string() : hub.midiFilter();
    in.live.midiSources = hubStatus.midiSources.size();
    // ADR-3419: what the hub hears from the chosen device, live input on or off.
    in.live.midiReceiving = hub.heard(hub.chosenMidiFilter(engine_->liveInputOn(), &settings_.live.midiInput)).receiving;
    in.live.liveInputOff = !engine_->liveSonic() && engine_->hasSong(); // ADR-3444: the scene reacts to the song
    in.live.midiMessages = hubStatus.midi.messages;
    in.live.oscOpen = hubStatus.oscOpen;
    in.live.oscPort = hubStatus.oscPort;
    in.live.oscMessages = hubStatus.osc.messages;
    in.live.audioOpen = engine_->hasLiveInput();
    in.live.audioProblem = liveShow_ != nullptr ? liveShow_->problem() : std::string();
    in.live.audioDevice = settings_.live.audioInput;
    in.live.audioReceiving = live.audioReceiving;
    // ADR-3445: the same smoothed number Show setup shows.
    in.live.audioLevelDb = panel_ != nullptr && ImGui::GetCurrentContext() != nullptr
                               ? static_cast<float>(panel_->inputMeter(*engine_).number)
                               : live.audioLevelDb;
    in.live.audioDropped = live.audioDropped;
    in.live.midiToFrameMs = live.midiToFrameMs;
    in.live.snapshotToFrameMs = live.snapshotToFrameMs;
    in.live.timbreMicros = live.timbreMicros;
    in.live.audioFrames = live.audioFrames;
    return in;
}

// ---- the Render workspace (ADR-2398; plan E-11) ----------------------------------------------------------------------

// ADR-2662: a folder the person named becomes writable for the person's session, and only theirs. Empty, or why not.
std::string Application::allowPersonsFolder(const std::filesystem::path& folder) {
    if (operator_ == nullptr) {
        return "Studio has no session to write with";
    }
    std::error_code ec;
    const std::filesystem::path absolute = std::filesystem::absolute(folder, ec).lexically_normal();
    if (auto r = operator_->session().grantWriteRoot(absolute); !r) {
        return r.error().message;
    }
    return {};
}

void Application::initRenderWorkspace() {
    if (operatorClient_ == nullptr || store_ == nullptr || panel_ == nullptr) {
        return;
    }
    render_ = std::make_unique<ui::workspace::RenderWorkspace>(*operatorClient_, *store_);
    ui::workspace::RenderHost& h = render_->host;
    h.facts = [this] {
        ui::workspace::ProjectRenderFacts f;
        const app::RenderSettings& s = engine_->renderSettings();
        f.width = static_cast<int>(s.width);
        f.height = static_cast<int>(s.height);
        f.fps = s.fps;
        f.songSeconds = engine_->hasAudio() ? engine_->durationSeconds() : 0.0;
        f.tier = s.tier;
        f.codec = s.codec;
        f.quality = s.quality;
        f.supersample = s.supersample;
        f.aovs = s.aovs;
        f.limits = s.limits;
        f.backend = s.backend;
        f.muxAudio = s.muxAudio;
        f.encoderThreads = s.encoderThreads;
        return f;
    };
    h.cameraNames = [this] {
        std::vector<std::string> names;
        if (const scene::Composition* comp = engine_->composition()) {
            for (const scene::CameraRig& rig : comp->cameraDirection().cameras) {
                names.push_back(rig.name);
            }
        }
        return names;
    };
    h.reveal = [this](const std::filesystem::path& file) {
        log::info("render: reveal {}", file.string());
        if (!options_.captureUi && options_.uiScript.empty()) {
            revealFile(file);
        }
    };
    // What the project's backend can encode here: the same list Advanced offers (ADR-383), never a codec that cannot run.
    h.codecs = [this] {
        return ui::availableCodecs(assets::nativeCodecs(), !assets::findFfmpeg().empty(), engine_->renderSettings().backend);
    };
    h.copy = [](const std::string& text) { ImGui::SetClipboardText(text.c_str()); };
    h.videosFolder = [this] { return std::filesystem::path(settings_.studio.videosFolder); };
    h.allowFolder = [this](const std::filesystem::path& folder) { return allowPersonsFolder(folder); };
    h.projectAway = [this] { return engine_->projectGone(); };
    h.takes = [this] { return takesList(); };
    // Choose...: a video is a file and a sequence is a folder full of them, so two different dialogs.
    h.chooseOutput = [this](bool video, std::function<void(std::string)> done) {
        if (window_ == nullptr) {
            return;
        }
        if (video) {
            window_->saveFileDialog(platform::Window::SaveKind::Video, [done = std::move(done)](std::string path) {
                if (!path.empty()) {
                    done(RenderSettings::withVideoExtension(path).string());
                }
            });
        } else {
            window_->chooseFolderDialog(std::move(done));
        }
    };
    h.viewportMatchesRender = [this] { return liftViewportLimits_; };
    h.setViewportMatchesRender = [this](bool on) { liftViewportLimits_ = on; };
    h.viewportSuspension = [this] {
        return ui::workspace::ViewportSuspension{viewportSuspended_, viewportFramesSuspended_};
    };
    h.framePreview = [this]() -> ui::RenderFramePreview* { return &renderPreview_; };
    h.videoBackends = [text = assets::describeVideoBackends()] { return text; }; // asked once, not every frame
    // Review: Create's compare viewer, with the output as A and the nearest other still as B.
    h.review = [this](const ui::workspace::ReviewPair& pair) {
        if (create_ == nullptr) {
            return;
        }
        ui::workspace::ViewerState& state = create_->viewer().state();
        ui::workspace::pickA(state, pair.a);
        ui::workspace::pickB(state, pair.b);
        (void)store_->setWorkspace(ui::shell::WorkspaceId::Create);
    };
}

// `--capture-ui-open render-form:video` sets the output to Video; `render-start:<start>:<end>` starts that range as the person would, once the project is open, so a
// capture photographs a job and its outputs.
void Application::serviceRenderCapture() {
    if (!options_.captureUi || render_ == nullptr || !store_->session.projectOpen() || shellFrames_ != 40) {
        return;
    }
    for (const std::string& what : options_.captureUiOpen) {
        if (what == "render-form:video") {
            render_->form().output = ui::workspace::RenderOutputKind::Video; // a capture of the Video rows
            continue;
        }
        if (!what.starts_with("render-start:")) {
            continue;
        }
        double start = 0.0;
        double end = 4.0;
        if (std::sscanf(what.c_str(), "render-start:%lf:%lf", &start, &end) != 2) {
            log::warn("--capture-ui-open: '{}' is not render-start:<start>:<end>", what);
            continue;
        }
        ui::workspace::RenderForm& form = render_->form();
        form.wholeSong = false;
        form.start = start;
        form.end = end;
        form.width = 480; // a capture's render is small: it proves the path, not the picture
        form.height = 270;
        form.fps = 24.0;
        render_->renderNow();
        log::info("render: capture started {}-{} s ({})", start, end, render_->problem());
    }
}

// ---- the inspector's editing half (ADR-2410, folded into Inspect) ----------------------------------------------------------------

// The `gesture` arm: three drags through the Inspect workspace, each checked for exactly one history entry.
void Application::bindGestureArm() {
    uiScript_.setGestureStep([this] {
        if (editDemoDrag_ >= 3) {
            // WE1's last step: Cmd+Z puts the last drag back, and it is one entry that goes (ADR-2422).
            if (!editDemoUndone_ && shellFrames_ >= editDemoAt_ + 10) {
                editDemoUndone_ = true;
                const std::size_t entries = edits_.history().undoSize();
                const bool done = edits_.execute(app::EditAction::Undo, *engine_);
                const std::size_t after = edits_.history().undoSize();
                const bool ok = done && entries > 0 && after + 1 == entries;
                const std::string say = fmt::format("undo of the last drag: {} (history {} -> {})", ok ? "one entry undone" : "FAILED",
                                                    entries, after);
                log::info("ui-script gesture: {}", say);
                uiScript_.report(ok, say);
            }
            return;
        }
        std::string say;
        (void)stepEditGestures(3, say);
        if (!say.empty()) {
            log::info("ui-script gesture: {}", say);
            uiScript_.report(!say.starts_with("FAILED"), say);
        }
    });
}

// ---- the live sweep (ADR-2446; plan Phase F, F-11) ---------------------------------------------------------------------

ui::studio::SweepFingerprint Application::sweepFingerprint() {
    ui::studio::SweepFingerprint f;
    f.projectRevision = store_->session.revisions.project;
    f.sceneRevision = store_->session.revisions.scene;
    f.dirty = store_->session.revisions.dirty;
    f.historyState = edits_.history().stateId();
    f.undoSize = edits_.history().undoSize();
    f.jobRecords = studioJobs_->list().size();
    f.jobsListed = store_->jobs.jobs.size();
    return f;
}

void Application::serviceFrameTimeProbe(double frameIntervalMs) {
    static const char* spec = std::getenv("AVGEN_FRAME_TIME_PROBE");
    if (spec == nullptr || probeLogged_ || store_ == nullptr || performController_ == nullptr) {
        return;
    }
    if (std::getenv("AVGEN_FRAME_TIME_GOLIVE") != nullptr && !probeWentLive_ && shellFrames_ >= 90 &&
        store_->session.projectOpen()) {
        probeWentLive_ = true;
        performController_->enter();
        (void)store_->setWorkspace(ui::shell::WorkspaceId::Perform);
    }
    constexpr std::uint64_t kSettleFrames = 600; // shaders, caches and the first show frames are not the steady loop
    if (shellFrames_ < kSettleFrames) {
        return;
    }
    probeFrames_.push_back(frameIntervalMs);
    std::string label = spec;
    std::size_t want = 1200;
    if (const std::size_t colon = label.find(':'); colon != std::string::npos) {
        want = static_cast<std::size_t>(std::max(10, std::atoi(label.c_str() + colon + 1)));
        label.resize(colon);
    }
    if (probeFrames_.size() < want) {
        return;
    }
    probeLogged_ = true;
    const ui::studio::CostSummary s = ui::studio::summarise(probeFrames_);
    const double budget = panel_ != nullptr && panel_->liveQuality.targetFrameMs > 0.0 ? panel_->liveQuality.targetFrameMs : 16.67;
    std::size_t missed = 0;
    for (const double ms : probeFrames_) {
        missed += ms >= budget * ui::kLateFrame ? 1 : 0; // a frame that took one and a half vsyncs or more was a visible miss
    }
    log::info("frame-time {}: {} frames, p50 {:.3f} ms, p99 {:.3f} ms, max {:.3f} ms, missed {} (> {:.2f} ms), show {}, workspace {}",
              label, s.samples, s.median, s.p99, s.max, missed, budget * ui::kLateFrame, store_->show.active ? "active" : "off",
              ui::shell::workspace(store_->workspace.current).key);
}

void Application::bindGoLiveArm() {
    goLive_ = GoLiveSweep{};
    uiScript_.setGoLiveStep([this] { stepGoLiveSweep(); });
}

// A show starts, then every registered command is asked to run, one at a time with two frames between so the session's
// revisions have been re-read, then every catalogue tool's gate is read and every held tool is called through a session
// the engine's policy covers. The judgement is `ui::studio::judgeCommand` / `judgeToolGate` / `judgeToolCall`.
void Application::stepGoLiveSweep() {
    GoLiveSweep& g = goLive_;
    if (g.stage >= 6 || store_ == nullptr || performController_ == nullptr || perform_ == nullptr) {
        return;
    }
    ++g.tick;
    const auto fail = [&](const std::string& what) {
        g.report.failures.push_back(what);
    };
    const auto finish = [&] {
        g.stage = 6;
        // Close the policy session while the host it was made on is alive: left to ~Application it outlived the host.
        if (g.policy != nullptr) {
            g.policy->close();
            g.policy.reset();
        }
        const std::string summary = g.report.summary();
        log::info("ui-script golive: {}", summary);
        for (const std::string& f : g.report.failures) {
            log::error("ui-script golive: FAIL {}", f);
            uiScript_.report(false, f, "golive");
        }
        uiScript_.report(g.report.ok(), summary, "golive");
    };
    switch (g.stage) {
    case 0: // wait for a project and a settled shell
        if (shellFrames_ < 90) {
            return;
        }
        if (!store_->session.projectOpen() && !store_->workspace.scratch) {
            if (g.tick > 1800) {
                fail("no project opened: run with --project");
                finish();
            }
            return;
        }
        g.baseline = sweepFingerprint();
        // The same two steps the Go-live sheet ends with, minus the sheet's questions: performance mode, then Perform.
        performController_->enter();
        (void)store_->setWorkspace(ui::shell::WorkspaceId::Perform);
        g.stage = 1;
        g.stageAt = g.tick;
        return;
    case 1: // the show is active in the store, and the availability cache has seen it
        if (!store_->show.active || !store_->show.performanceMode) {
            if (g.tick - g.stageAt > 600) {
                fail("the show never became active");
                finish();
            }
            return;
        }
        if (g.tick - g.stageAt < 5) {
            return;
        }
        g.commands.clear();
        for (const ui::shell::Command* c : commands_.all()) {
            if (c->id != ui::shell::cmd::kRecord) { // ADR-3336: only a person records, never a script
                g.commands.push_back(c->id);
            }
        }
        g.index = 0;
        g.stage = 2;
        g.stageAt = g.tick;
        return;
    case 2: { // one command per three frames: ask, wait, judge
        if (!g.pending.empty()) {
            if (g.tick - g.stageAt < 3) {
                return;
            }
            if (const ui::shell::Command* c = commands_.find(g.pending)) {
                const ui::studio::SweepJudgement j = ui::studio::judgeCommand(*c, g.gate, g.ran, g.before, sweepFingerprint());
                g.report.add(j, false);
            }
            g.pending.clear();
            ++g.index;
        }
        if (g.index >= g.commands.size()) {
            g.stage = 3;
            g.stageAt = g.tick;
            return;
        }
        const std::string& id = g.commands[g.index];
        const ui::shell::Command* c = commands_.find(id);
        if (c == nullptr) {
            ++g.index;
            return;
        }
        if (!store_->show.active) {
            fail("the show stopped during the sweep, at " + id);
            finish();
            return;
        }
        const ui::shell::GateContext ctx = shellHost().gates;
        g.before = sweepFingerprint();
        g.gate = commands_.invoke(id, ctx);
        g.ran = g.gate.enabled();
        g.pending = id;
        g.stageAt = g.tick;
        return;
    }
    case 3: { // every tool's gate, and a values gesture stays reachable
        for (const ui::session::ToolId& t : ui::session::tool::kAll) {
            g.report.add(ui::studio::judgeToolGate(t, store_->availability.gate(t)), true);
        }
        if (!store_->availability.gate(ui::session::tool::transaction_begin, "values").enabled()) {
            fail("tool transaction.begin scope=values is refused during a show; a values gesture must stay reachable");
        }
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::StudioAgent, "golive-sweep", "1"};
        o.policy = api::HostPolicy::Live;
        if (auto made = api::Session::create(std::move(o), *host_)) {
            g.policy = std::move(*made);
        } else {
            fail("could not open a policy-covered session: " + made.error().message);
        }
        g.index = 0;
        g.stage = 4;
        g.stageAt = g.tick;
        return;
    }
    case 4: { // each held tool, called with no arguments through the covered session, a few per frame
        if (g.policy == nullptr) {
            g.stage = 5;
            return;
        }
        const auto& all = ui::session::tool::kAll;
        for (int n = 0; n < 8 && g.index < all.size(); ++n, ++g.index) {
            const ui::session::ToolId& t = all[g.index];
            if (t.tierFor() == ui::session::LiveTier::Safe) {
                continue;
            }
            const api::CallResult r = g.policy->call(std::string(t.name), nlohmann::json::object());
            const bool busy = !r.success && r.error && r.error->code == ai::ToolErrorCode::Busy &&
                              r.error->details.is_object() && r.error->details.contains("liveShow");
            g.report.addCall(ui::studio::judgeToolCall(t, r.success, busy), busy, r.success);
        }
        if (g.index >= all.size()) {
            g.stage = 5;
            g.stageAt = g.tick;
        }
        return;
    }
    case 5: { // the whole sweep left the show as it found it
        if (g.tick - g.stageAt < 4) {
            return;
        }
        const std::string moved = ui::studio::describeChange(g.baseline, sweepFingerprint());
        if (!moved.empty()) {
            fail("the sweep as a whole changed the show: " + moved);
        }
        if (!store_->show.active) {
            fail("the show was not active at the end");
        }
        finish();
        return;
    }
    default: return;
    }
}

bool Application::viewportKeepsFilm() const {
    return store_ != nullptr && store_->workspace.current == ui::shell::WorkspaceId::Inspect;
}

// G-9: deleting a cut is the one camera action Resume cannot undo, so it asks first (it did in the Auto-director panel).
void Application::drawCameraModals() {
    if (askDiscardCut_) {
        ImGui::OpenPopup("Discard the director's cut?");
        askDiscardCut_ = false;
    }
    // ADR-2663: the kit's dialog: Keep It (Cancel) then Discard on the right; Escape keeps it.
    if (ui::kit::beginDialog(nullptr, "", "Discard the director's cut?", false, 460.0f)) {
        ImGui::TextWrapped("The camera moves are deleted, and the timing that world effects such as the hero pulse follow. "
                           "You can't undo this. Enable Auto-director makes a new cut, but not the same one.");
        const ui::kit::DialogButton buttons[] = {
            {"Keep it", ui::kit::ButtonRole::Cancel, ui::session::Gate::ok()},
            {"Discard", ui::kit::ButtonRole::Destructive, ui::session::Gate::ok()},
        };
        const int pressed = ui::kit::dialogFooter(buttons);
        if (pressed == 1 && panel_ != nullptr && panel_->onDiscardDirectorsCut) {
            panel_->onDiscardDirectorsCut();
        }
        ui::kit::endDialog(nullptr, "", pressed >= 0);
    }
}

// The editing half of Inspect (its inspector rows, Problems, History, Timeline and the Stems tab's controls), on the
// operator's client. Inspect draws its windows; this supplies what they call.
void Application::initInspectEditor() {
    if (operatorClient_ == nullptr || store_ == nullptr || panel_ == nullptr || inspect_ == nullptr) {
        return;
    }
    edit_ = std::make_unique<ui::workspace::InspectEditor>(*operatorClient_, *store_, *inspect_);
    edit_->edits = &edits_;
    inspect_->editor = edit_.get();
    ui::workspace::EditHost& h = edit_->host;
    h.transport = [this] {
        const TransportSnapshot s = engine_->transport().snapshot();
        ui::edit::TransportFacts f;
        f.playing = s.playing();
        f.position = s.positionSeconds;
        f.duration = s.durationSeconds;
        f.rate = s.rate;
        f.fps = s.frameRate.fps() > 0.0 ? s.frameRate.fps() : 30.0;
        f.loop = s.loop.enabled;
        f.volume = engine_->volume();
        return f;
    };
    h.contactSounds = [this] { // ADR-3241
        using Facts = ui::workspace::ContactSoundFacts;
        using State = ContactSoundPreview::State;
        Facts f;
        if (const scene::Composition* c = engine_->composition(); c != nullptr) {
            const contact::RuleSet& rules = c->contactRules();
            f.ruled = contact::playsSounds(rules);
            f.on = rules.sound.on;
            f.level = static_cast<double>(rules.sound.level);
        }
        const State state = contactSounds_.state();
        f.track = state == State::Making ? Facts::Track::Making
                  : state == State::Ready ? Facts::Track::Ready
                  : state == State::Failed ? Facts::Track::Failed
                                           : Facts::Track::None;
        return f;
    };
    ui::workspace::TransportHooks hooks;
    hooks.transport = h.transport;
    hooks.play = [this] { (void)engine_->play(); };
    hooks.pause = [this] { engine_->pause(); };
    hooks.stop = [this] { engine_->stop(); };
    hooks.setLoop = [this](bool on) {
        Transport& t = engine_->transport();
        t.setLoopEnabled(on);
        if (t.loop().enabled && !t.loop().usable() && t.durationSeconds() > 0.0) {
            t.setLoop(TransportLoop{true, 0.0, t.durationSeconds()}); // the loop needs a range; the whole piece is never wrong
        }
    };
    hooks.setRate = [this](double rate) { (void)engine_->transport().setRate(rate); };
    hooks.setVolume = [this](float v) { engine_->setVolume(v); };
    // ADR-2895: Inspect docks the same transport strip under its viewport, on the same hooks.
    inspect_->host.transportHooks = hooks;
    h.copy = [](const std::string& text) { ImGui::SetClipboardText(text.c_str()); };
    h.midiLearn = [this](const std::string& path) { panel_->midi.learnFor(*engine_, path); };
    h.midiAvailable = [] { return true; };
    h.midiTargets = [this] {
        std::map<std::string, std::string> out;
        const control::ControlMap map = engine_->control().activeMap();
        for (const control::ResolvedMapping& r : control::resolveMidiMappings(map, engine_->midiSceneKey())) {
            if (r.state != control::MidiMappingState::Active || r.binding->target.parameter.empty()) {
                continue;
            }
            std::string& by = out[r.binding->target.parameter];
            by += (by.empty() ? "" : ", ") + control::midiSourceLabel(*r.binding);
        }
        return out;
    };
    h.openMidi = [this](const std::string&) { panel_->revealPanel("MIDI"); };
    h.jumpTo = [this](std::size_t depth) { return edits_.jumpTo(depth, *engine_); };
    h.openAdvanced = [this] { (void)store_->setWorkspace(ui::shell::WorkspaceId::Advanced); };
    // A row's route badge: Advanced > Modulation > Routes, on that route.
    h.openModulation = [this](const std::string& source, const std::string& target) {
        panel_->showRoute(source, target);
    };
    // G-9: Re-cut is Camera > Enable Auto-director, with the same gate.
    h.recutDirector = [this] {
        if (panel_->onDirectCamera) {
            panel_->onDirectCamera();
        }
    };
    h.recutGate = [this] {
        const ui::shell::Command* c = commands_.find("camera.enable_director");
        return c != nullptr && c->gate ? c->gate() : ui::session::Gate{ui::session::GateState::Disabled, "Not available", {}};
    };
    h.pickAudioFile = [this](std::function<void(std::string)> done) {
        window_->openFileDialog(platform::Window::DialogKind::Audio, std::move(done));
    };
    h.openWorkspace = [this](ui::edit::Workspace w) {
        using Id = ui::shell::WorkspaceId;
        (void)store_->setWorkspace(w == ui::edit::Workspace::Render ? Id::Render
                                   : w == ui::edit::Workspace::Inspect ? Id::Inspect
                                                                       : Id::Advanced);
    };
}

// Create's change rows and the Camera menu open Inspect on one selection and one section. The editor does what the
// pointer table says; Studio then shows Inspect (or the other workspace the table names).
void Application::openInInspect(const ui::edit::EditorTarget& target) {
    if (edit_ == nullptr || store_ == nullptr) {
        return;
    }
    const std::string note = edit_->open(target);
    if (note.empty() && target.workspace == ui::edit::Workspace::Inspect) {
        (void)store_->setWorkspace(ui::shell::WorkspaceId::Inspect);
    } else if (!note.empty()) {
        log::info("inspect: {}", note);
    }
}

// One drag per stage through the inspector's own row gesture: press, six drag frames, release. The history gains
// exactly one entry per drag, which is what the plan's acceptance step checks (E-1). Returns true while more is to do.
bool Application::stepEditGestures(int drags, std::string& say) {
    if (editDemoDrag_ >= drags) {
        return false;
    }
    if (edit_ == nullptr || !store_->session.projectOpen() || store_->workspace.current != ui::shell::WorkspaceId::Inspect ||
        shellFrames_ < 60 || shellFrames_ < editDemoAt_ + 3) {
        return editDemoDrag_ < drags;
    }
    editDemoAt_ = shellFrames_;
    ui::inspect::InspectModel& model = inspect_->model();
    ui::kit::RowGesture& g = edit_->gesture();
    const auto now = std::chrono::steady_clock::now();
    switch (editDemoStage_) {
    case 0: { // select something that has values
        if (!model.summaryKnown() || model.tree().size() == 0) {
            return true;
        }
        if (!editDemoLook_.empty()) {
            // A look, not a node: the Environment is selected and the first of its rows whose path holds the word is dragged.
            if (edit_->rowsDrawn() == 0 || (editDemoFrames_++ % 30) == 0) {
                ui::selectWorld(*store_, ui::WorldSelection{ui::WorldSelection::Kind::Environment, ""});
            }
        } else if (store_->workspace.project.selection.empty() || (edit_->rowsDrawn() == 0 && ++editDemoFrames_ > 40)) {
            editDemoFrames_ = 0;
            const std::size_t i = std::min(editDemoNode_++, model.tree().size() - 1);
            store_->select({ui::SelectionRef{ui::SelectionRef::Kind::Node, model.tree().node(i).name}});
            return true;
        }
        // The rows the inspector drew, reused in turn when more drags are asked for than it has rows (the hitch run).
        const int rowCount = static_cast<int>(edit_->rowsDrawn());
        if (rowCount == 0) {
            return true;
        }
        int rowAt = editDemoDrag_ % rowCount;
        if (!editDemoLook_.empty()) {
            rowAt = -1;
            for (int i = 0; i < rowCount; ++i) {
                if (edit_->firstRowPath(i).find(editDemoLook_) != std::string::npos) {
                    rowAt = i;
                    break;
                }
            }
            if (rowAt < 0) {
                return true; // the Environment's rows are not drawn yet
            }
        }
        editDemoPath_ = edit_->firstRowPath(rowAt);
        if (editDemoPath_.empty()) {
            return true;
        }
        const ui::kit::RowFacts* facts = edit_->reader().facts(editDemoPath_);
        if (facts == nullptr || facts->base.empty()) {
            return true;
        }
        editDemoBase_ = facts->base;
        editDemoBefore_ = edits_.history().undoSize();
        const ui::session::Gate gate = ui::kit::rowEditGate(store_->availability);
        const bool pressed = g.press(gate, "Set " + facts->label, editDemoPath_, editDemoBase_, now);
        // Mouse-down as the person feels it: the press through the row gesture and the session, on the UI thread.
        editDemoPressMs_.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - now).count());
        if (!pressed) {
            say = "the drag was refused: " + (g.notice(now) != nullptr ? *g.notice(now) : std::string("no reason given"));
            editDemoDrag_ = drags;
            return false;
        }
        editDemoFrames_ = 0;
        editDemoStage_ = 1;
        return true;
    }
    case 1: { // drag
        std::vector<float> v = editDemoBase_;
        const ui::kit::RowFacts* facts = edit_->reader().facts(editDemoPath_);
        const float span = std::max(0.05f, std::abs(v.empty() ? 0.0f : v[0]) * 0.05f);
        // Away from the nearer limit, so a value already at its maximum still moves.
        const bool down = facts != nullptr && !v.empty() && v[0] + span * 6.0f > facts->hardMax;
        for (float& c : v) {
            c += (down ? -span : span) * static_cast<float>(editDemoFrames_ + 1);
        }
        if (facts != nullptr && facts->kind == "bool") {
            v[0] = editDemoBase_[0] > 0.5f ? 0.0f : 1.0f;
        }
        g.drag(v);
        if (++editDemoFrames_ >= 6) {
            editDemoStage_ = 2;
        }
        return true;
    }
    default: { // release
        const bool committed = g.release(now);
        const std::size_t after = edits_.history().undoSize();
        say = fmt::format("drag {} of '{}': {} history entr{} ({} -> {})", editDemoDrag_ + 1, editDemoPath_,
                          after - std::min(after, editDemoBefore_), after - std::min(after, editDemoBefore_) == 1 ? "y" : "ies",
                          editDemoBefore_, after);
        if (!committed || after != editDemoBefore_ + 1) {
            say += " -- NOT one entry per drag";
            say = "FAILED: " + say;
        }
        ++editDemoDrag_;
        editDemoStage_ = 0;
        editDemoFrames_ = 0;
        if (editDemoDrag_ >= drags && !editDemoPressMs_.empty()) {
            std::vector<double> sorted = editDemoPressMs_;
            std::sort(sorted.begin(), sorted.end());
            const auto at = [&](double q) { return sorted[static_cast<std::size_t>(q * static_cast<double>(sorted.size() - 1) + 0.5)]; };
            log::info("inspect-drag: mouse-down over {} gestures: p50 {:.3f} ms, p95 {:.3f} ms, max {:.3f} ms", sorted.size(), at(0.5),
                      at(0.95), sorted.back());
        }
        return editDemoDrag_ < drags;
    }
    }
}

// A bottom tab by name ("assets", "stems", "problems", "history", "timeline"), or nothing for a name it does not know.
static std::optional<ui::inspect::InspectWorkspace::Bottom> bottomTabNamed(const std::string& name) {
    using B = ui::inspect::InspectWorkspace::Bottom;
    if (name == "assets") return B::Assets;
    if (name == "stems") return B::Stems;
    if (name == "problems") return B::Problems;
    if (name == "history") return B::History;
    if (name == "timeline") return B::Timeline;
    return std::nullopt;
}

// --capture-ui-open inspect-drag:<tab>: two real drags through the inspector's rows, then the named bottom tab.
void Application::serviceEditCapture() {
    if (!options_.captureUi || options_.captureUiOpen.empty() || edit_ == nullptr) {
        return;
    }
    for (const std::string& what : options_.captureUiOpen) {
        if (what.starts_with("inspect-tab:") && shellFrames_ % 20 == 0 && shellFrames_ > 60) {
            // a tab by name, with no demo drags first (a project with no nodes)
            if (const auto tab = bottomTabNamed(what.substr(12))) {
                inspect_->showBottom(*tab);
            }
            continue;
        }
        if (what.starts_with("inspect-select:")) {
            // ADR-2422: put a real selection in the inspector for the look capture. `node[:name]`, `light[:name]`,
            // `environment`, `camera`. Tried every 30 frames until the project's outline is known.
            if (!store_->session.projectOpen() || shellFrames_ < 60 || shellFrames_ % 30 != 0) {
                continue;
            }
            const std::string spec = what.substr(15);
            const std::size_t colon = spec.find(':');
            const std::string kind = spec.substr(0, colon);
            const std::string name = colon == std::string::npos ? std::string{} : spec.substr(colon + 1);
            ui::inspect::InspectModel& model = inspect_->model();
            if (kind == "environment") {
                ui::selectWorld(*store_, ui::WorldSelection{ui::WorldSelection::Kind::Environment, ""});
            } else if (kind == "camera") {
                if (name.empty()) {
                    ui::selectWorld(*store_, ui::WorldSelection{ui::WorldSelection::Kind::Camera, ""});
                } else {
                    store_->select({ui::SelectionRef{ui::SelectionRef::Kind::Camera, name}}); // a rig, by name (G-9)
                }
            } else if (kind == "light") {
                for (const auto& l : model.lights()) {
                    if (!l.derived && (name.empty() || l.name == name)) {
                        store_->select({ui::SelectionRef{ui::SelectionRef::Kind::Light, l.name}});
                        break;
                    }
                }
            } else if (kind == "node" && model.summaryKnown() && model.tree().size() > 0) {
                std::string pick;
                for (std::size_t i = 0; i < model.tree().size() && pick.empty(); ++i) {
                    if (!name.empty() ? model.tree().node(i).name == name : i == 0) {
                        pick = model.tree().node(i).name;
                    }
                }
                if (!pick.empty()) {
                    store_->select({ui::SelectionRef{ui::SelectionRef::Kind::Node, pick}});
                }
            }
            continue;
        }
        if (what == "inspect-view:film" && shellFrames_ == 90) {
            viewportView_ = scene::ViewportView{scene::ViewportCamera::Film, scene::kNoCamera}; // what the project renders
            applyViewportView();
            continue;
        }
        if (what.starts_with("inspect-timeline:") && shellFrames_ % 20 == 0 && shellFrames_ > 120) {
            edit_->showTimelineList(what.substr(17)); // shots, markers or keys
            continue;
        }
        if (what.starts_with("inspect-layer:")) {
            // The Layers panel: `inspect-layer:<feature>:off` hides it, `:on` shows it again, once, at frame 120.
            if (draft_ != nullptr && store_->session.projectOpen() && shellFrames_ == 120) {
                const std::string spec = what.substr(14);
                const std::size_t colon = spec.rfind(':');
                if (colon != std::string::npos) {
                    draft_->model().setLayerHidden(spec.substr(0, colon), spec.substr(colon + 1) == "off");
                    log::info("inspect-layer: {} {}", spec.substr(0, colon), spec.substr(colon + 1));
                }
            }
            continue;
        }
        if (what == "inspect-problems") {
            // E-10: the Problems tab with a real Validate on the open project.
            if (store_->session.projectOpen() && shellFrames_ >= 90 && shellFrames_ % 30 == 0) {
                if (!edit_->problems().validated()) {
                    (void)edit_->validate();
                }
                inspect_->showBottom(ui::inspect::InspectWorkspace::Bottom::Problems);
            }
            continue;
        }
        if (!what.starts_with("inspect-drag:")) {
            continue;
        }
        // `inspect-drag:<tab>[:<drags>]`: two drags unless a count is given (the mouse-down measurement asks for 25).
        std::string tab = what.substr(13);
        int drags = 2;
        if (const std::size_t colon = tab.find(':'); colon != std::string::npos) {
            std::string rest = tab.substr(colon + 1);
            tab.resize(colon);
            if (const std::size_t second = rest.find(':'); second != std::string::npos) {
                editDemoLook_ = rest.substr(second + 1); // `inspect-drag:<tab>:<n>:<word>`: drag the Environment row holding <word>
                rest.resize(second);
            }
            drags = std::max(1, std::atoi(rest.c_str()));
        }
        std::string say;
        const bool more = stepEditGestures(drags, say);
        if (!say.empty()) {
            log::info("inspect-drag: {}", say);
        }
        if (!more && shellFrames_ % 20 == 0) {
            if (const auto bottom = bottomTabNamed(tab)) {
                inspect_->showBottom(*bottom);
            }
        }
    }
}

// --capture-ui-open for Inspect (ADR-2368): `inspect-demo:<stage>` runs the D1 acceptance demo up to <stage> (outline,
// search, asset, select-all, node, reveal) and logs every step; `inspect-bottom:stems` brings the Stems tab forward;
// `palette:<query>` opens Go to Anything with the query typed, shortly before the capture.
void Application::serviceInspectCapture() {
    if (!options_.captureUi || options_.captureUiOpen.empty() || inspect_ == nullptr) {
        return;
    }
    const std::uint64_t paletteFrame = static_cast<std::uint64_t>(std::max(2, options_.captureUiFrame - 90));
    static const std::array<std::string_view, 6> kStages{"outline", "search", "asset", "select-all", "node", "reveal"};
    for (const std::string& what : options_.captureUiOpen) {
        if (what.starts_with("palette:") && shellFrames_ == paletteFrame) {
            shell_.openPalette(what.substr(8));
            log::info("inspect-demo: Go to Anything opened with '{}'", what.substr(8));
        } else if (what == "inspect-bottom:stems" && store_->session.projectOpen() && shellFrames_ % 30 == 0) {
            inspect_->showBottom(ui::inspect::InspectWorkspace::Bottom::Stems);
        } else if (what.starts_with("draft-demo:")) {
            runDraftDemo(what.substr(11));
        } else if (what.starts_with("notes-demo:")) {
            runNotesDemo(what.substr(11));
        } else if (what.starts_with("inspect-demo:")) {
            const std::string_view until = std::string_view(what).substr(13);
            const auto last = std::find(kStages.begin(), kStages.end(), until);
            if (last == kStages.end()) {
                continue;
            }
            const int lastStage = static_cast<int>(last - kStages.begin());
            runInspectDemo(lastStage);
        }
    }
}

// 114 D2: the Draft view's capture demo, scripted by `--capture-ui-open draft-demo:<stage>` in the Inspect workspace.
//   switch   Draft on at frame 50: the switch and the badge.
//   popover  Draft on, then the override popover open at frame 90.
//   still    Draft on, then "Render this view" at frame 90; the still shows when the job finishes (logged).
//   output   Draft on, then an output window opens at frame 100: the switch disables and the chip reads FULL - output open.
void Application::runDraftDemo(const std::string& stage) {
    if (draft_ == nullptr || !store_->session.projectOpen() || shellFrames_ < 50) {
        return;
    }
    ui::draft::DraftModel& m = draft_->model();
    if (shellFrames_ == 50 || (shellFrames_ % 60 == 0 && !m.report().draft && stage != "output" && shellFrames_ < 300)) {
        m.setMode(true);
    }
    if (stage == "popover" && shellFrames_ == 90) {
        draft_->openPopoverNext();
    } else if (stage == "still") {
        if (shellFrames_ == 90) {
            log::info("draft-demo: Render this view (draft {})", m.report().draft);
            m.renderThisView();
        }
        if (m.capture().still() != nullptr && draftDemoLogged_ == 0) {
            draftDemoLogged_ = shellFrames_;
            log::info("draft-demo: the still is showing at frame {}", shellFrames_);
        }
    } else if (stage == "output" && shellFrames_ == 100) {
        OutputDesc desc;
        desc.name = "draft-demo-output";
        desc.width = 640;
        desc.height = 360;
        if (auto r = outputs_.add(desc); !r) {
            log::error("draft-demo: output: {}", r.error().message);
        }
        if (auto r = outputs_.open(*context_, *shaders_); !r) {
            log::warn("draft-demo: outputs: {}", r.error().message);
        }
        log::info("draft-demo: an output is open ({} open)", outputs_.openCount());
    }
    if (shellFrames_ % 60 == 0) {
        log::info("draft-demo: frame {} draft={} reason={} chip={} switch={} held={}", shellFrames_, m.report().draft,
                  m.report().reason.value_or("-"), m.forcedChip().text().value_or("-"),
                  static_cast<int>(ui::draft::switchView(m.switchFacts()).state), heldFrame_.held());
    }
}

// C1: the notes' demo, scripted for the capture. `viewport` (Inspect): a pin snapped through the real pick, a box, a time
// note, then the Note tool on; `list` (Create): what the journal holds after a reopen, the first note selected. Each step
// logs what it did. Needs the Inspect (or Create) workspace to be the start workspace.
void Application::runNotesDemo(const std::string& which) {
    if (!store_->session.projectOpen() || create_ == nullptr || shellFrames_ < 100) {
        return;
    }
    ui::workspace::NotesController& n = create_->notes();
    const ui::workspace::NotesModel& notes = create_->model().notes();
    if (which == "list") {
        if (notesDemoStage_ == 0 && store_->workspace.current == ui::shell::WorkspaceId::Create) {
            log::info("notes-demo: after a reopen the journal holds {} notes ({} open)", notes.live().size(), notes.openCount());
            for (const ui::workspace::Note* note : notes.live()) {
                log::info("notes-demo:   #{} {} \"{}\" node '{}' at {} on {}", notes.numberOf(note->id), note->kind, note->text,
                          note->node, ui::workspace::momentLabel(*note), ui::workspace::whereLabel(*note));
            }
            if (!notes.live().empty()) {
                n.select(notes.live().front()->id);
            }
            notesDemoStage_ = 1;
        }
        return;
    }
    // One step at a time: a note's snap answers before the next gesture asks the one viewport pick again.
    if (which != "viewport" || store_->workspace.current != ui::shell::WorkspaceId::Inspect || n.composing() ||
        n.snapPending() || shellFrames_ < notesDemoAt_ + 12) {
        return;
    }
    notesDemoAt_ = shellFrames_;
    switch (notesDemoStage_++) {
    case 0:
        log::info("notes-demo: a pin on a meter bar");
        n.scriptGesture(0.145, 0.25, 0.145, 0.25, "too white on the kick");
        break;
    case 1:
        log::info("notes-demo: a box in the upper left");
        n.scriptGesture(0.03, 0.08, 0.31, 0.46, "this area should stay darker");
        break;
    case 2:
        log::info("notes-demo: a time note at the playhead");
        (void)n.scriptTimeNote(-1.0, "the build-up starts too early");
        break;
    case 3:
        if (!notes.live().empty()) {
            n.select(notes.live().front()->id);
        }
        log::info("notes-demo: {} notes, {} open", notes.live().size(), notes.openCount());
        break;
    default:
        break;
    }
}

// The D1 acceptance demo (plan section 11, Phase D1), scripted for the gate: each stage waits for what it needs, does
// one thing a person would, and logs what Inspect then shows. Stops after `lastStage`, so a capture photographs it.
void Application::runInspectDemo(int lastStage) {
    if (inspectDemoStage_ > lastStage || !store_->session.projectOpen() ||
        store_->workspace.current != ui::shell::WorkspaceId::Inspect) {
        return;
    }
    ui::inspect::InspectModel& m = inspect_->model();
    const std::string needle = "elder";
    switch (inspectDemoStage_) {
    case 0: { // the outline
        if (!m.summaryKnown()) {
            return;
        }
        const ui::inspect::OutlineTree& t = m.tree();
        std::size_t parented = 0;
        std::size_t depth = 0;
        for (std::size_t i = 0; i < t.size(); ++i) {
            const std::size_t d = t.ancestors(i).size();
            parented += d > 0 ? 1 : 0;
            depth = std::max(depth, d);
        }
        std::string kinds;
        for (const auto& [kind, n] : t.kindCounts()) {
            kinds += fmt::format("{} {}, ", kind, n);
        }
        log::info("inspect-demo: 1 outline: {} nodes in their hierarchy ({} roots, {} under a parent, depth {}); {}",
                  t.size(), t.roots().size(), parented, depth, kinds);
        ++inspectDemoStage_;
        return;
    }
    case 1: { // search
        if (!inspectDemoWaiting_) {
            inspect_->setOutlineSearch(needle);
            const auto rows = m.tree().rows(inspect_->outlineView());
            log::info("inspect-demo: 2 search: outline search '{}' matches {} node name(s); searching assets for it",
                      needle, rows.size());
            inspect_->searchAssets(needle);
            inspectDemoWaiting_ = true;
            return;
        }
        if (m.assetsFor() != needle || m.assetsPending()) {
            return;
        }
        std::string names;
        for (const ui::inspect::AssetRow& r : m.assets().rows) {
            names += fmt::format("{} ({}, {}); ", r.name, r.type, r.source);
            if (inspectDemoAsset_.empty() && r.type == "model") {
                inspectDemoAsset_ = r.id;
            }
        }
        log::info("inspect-demo: 2 search: {} asset(s) match '{}': {}", m.assets().rows.size(), needle, names);
        inspectDemoWaiting_ = false;
        ++inspectDemoStage_;
        return;
    }
    case 2: { // open the asset
        if (inspectDemoAsset_.empty()) {
            log::error("inspect-demo: no model asset matches '{}'", needle);
            inspectDemoStage_ = 99;
            return;
        }
        if (!inspectDemoWaiting_) {
            inspect_->openAsset(inspectDemoAsset_);
            inspectDemoWaiting_ = true;
            return;
        }
        if (!m.usedBy().known || !m.assetDetail()) {
            return;
        }
        const auto& users = m.usedBy().nodes;
        std::string first;
        for (std::size_t i = 0; i < users.size() && i < 5; ++i) {
            first += users[i] + " ";
        }
        log::info("inspect-demo: 3 asset: {} ({}, {}); used by {} node(s): {}...; scene document reads {}",
                  m.assetDetail()->id, m.assetDetail()->type,
                  m.assetDetail()->hasManifest ? "import record" : "no import record", users.size(), first,
                  m.documentReads());
        inspectDemoWaiting_ = false;
        ++inspectDemoStage_;
        return;
    }
    case 3: { // select all users
        std::vector<ui::SelectionRef> refs;
        for (const std::string& n : m.usedBy().nodes) {
            refs.push_back({ui::SelectionRef::Kind::Node, n});
        }
        store_->select(std::move(refs));
        store_->inspect({ui::studio::InspectedSubject::Kind::Asset, {}, inspectDemoAsset_, {}});
        store_->syncSelection();
        const ui::WorldSelection legacy = ui::worldSelectionOf(store_->workspace.project);
        log::info("inspect-demo: 4 select all: {} node(s) selected; world editor {} ; legacy World panel shows '{}'",
                  store_->workspace.project.selection.size(), panel_->editor.selection.size(), legacy.name);
        ++inspectDemoStage_;
        return;
    }
    case 4: { // select one: the inspector shows its asset
        if (!inspectDemoWaiting_) {
            if (m.usedBy().nodes.empty()) {
                inspectDemoStage_ = 99;
                return;
            }
            store_->select({{ui::SelectionRef::Kind::Node, m.usedBy().nodes.front()}});
            inspectDemoWaiting_ = true;
            return;
        }
        if (!m.nodeFacts() || !m.nodeAsset()) {
            return;
        }
        log::info("inspect-demo: 5 select one: '{}' -- the inspector shows its asset {} ({}): {}",
                  m.nodeFacts()->name, m.nodeAsset()->id, m.nodeFacts()->asset,
                  m.nodeAsset()->id == inspectDemoAsset_ ? "the asset that was opened" : "ANOTHER asset");
        inspectDemoWaiting_ = false;
        ++inspectDemoStage_;
        return;
    }
    case 5: { // reveal (logged, never opened in a gate)
        if (m.nodeAsset() && inspect_->host.reveal) {
            inspect_->host.reveal(m.nodeAsset()->path);
        }
        log::info("inspect-demo: 6 reveal: logged above; Finder not opened (capture)");
        ++inspectDemoStage_;
        return;
    }
    default: return;
    }
}

std::string Application::playingStatusLine() {
    ui::studio::PlayingFacts f;
    f.apart = engine_->playingApart();
    f.played = engine_->performance().played();
    f.heldBack = engine_->heldBack();
    const Engine::PlayedApart& last = engine_->playedApart();
    const auto now = std::chrono::steady_clock::now();
    if (last.count != seenPlayedApart_) {
        seenPlayedApart_ = last.count;
        playedApartAt_ = now;
    }
    if (!f.apart && last.count > 0 && now - playedApartAt_ < std::chrono::seconds(20)) {
        f.kept = last.result.kept;
        for (const std::string& path : last.result.theirs) {
            const params::IParameter* p = engine_->params().find(path);
            f.theirs.push_back(p != nullptr ? p->label() : path);
        }
    }
    return ui::studio::playingLine(f);
}

ui::shell::ShellHost Application::shellHost() {
    ui::shell::ShellHost host;
    host.store = store_.get();
    host.commands = &commands_;
    host.now = std::chrono::steady_clock::now();
    host.gates.showActive = store_ != nullptr && (store_->show.active || store_->show.performanceMode);
    if (store_ != nullptr) {
        ui::studio::StudioStore* store = store_.get();
        host.gates.toolGate = [store](const ui::session::ToolId& t) { return store->availability.gate(t); };
    }
    return host;
}

namespace {
const ui::shell::AboutFacts& aboutFacts() {
    static const ui::shell::AboutFacts facts = [] {
        const api::VersionInfo& v = api::version();
        ui::shell::AboutFacts f{v.engine, v.revision, build::date(), v.buildType, {}};
#ifdef __APPLE__
        const auto ask = [](const char* name) {
            char text[128] = {};
            std::size_t size = sizeof text - 1;
            return ::sysctlbyname(name, text, &size, nullptr, 0) == 0 ? std::string(text) : std::string("?");
        };
        f.system = "macOS " + ask("kern.osproductversion") + ", " + ask("machdep.cpu.brand_string");
#endif
        return f;
    }();
    return facts;
}
} // namespace

void Application::drawStudioShell(const ::avgen::ui::FrameStats& stats) {
    if (store_ == nullptr || panel_ == nullptr || operator_ == nullptr) {
        return;
    }
    ui::shell::ShellHost host = shellHost();
    performFrameMs_ = stats.frameIntervalMs;
    serviceFrameTimeProbe(stats.frameIntervalMs);
    performGpuMs_ = stats.gpuFrameMs;
    performCpuMs_ = stats.cpuFrameMs;
    if (perform_ != nullptr) {
        perform_->update(host.now, stats.frameIntervalMs / 1000.0); // every frame: the show follows the host's mode
    }
    serviceClaudeAccounts();
    if (claudeAccounts_ != nullptr) {
        host.accountMenu = ui::shell::accountMenuFrom(*claudeAccounts_, store_->prefs.manualOnly);
        host.accountMenu.choose = [this](const std::string& id) {
            if (claudeAccounts_->setActive(id)) {
                saveSettings();
            }
        };
        host.accountMenu.manage = [this] {
            panel_->settings.show(ui::SettingsPanel::Section::Assistant);
            shell_.openSettings();
        };
        host.accountMenu.opened = [this] { claudeAccounts_->checkAll(); };
    }
    const bool geminiInUse = gemini_ != nullptr && ai_ != nullptr && ai_->assistant() == ai::AssistantKind::Gemini;
    if (geminiInUse) { // ADR-3400: the same menu, for the assistant in use
        host.accountMenu = ui::shell::accountMenuFrom(*gemini_, store_->prefs.manualOnly);
        host.accountMenu.manage = [this] {
            panel_->settings.show(ui::SettingsPanel::Section::Assistant);
            shell_.openSettings();
        };
        host.accountMenu.opened = [this] { gemini_->check(); };
    }
    host.menuExtension = [this](std::string_view menu, int section) { panel_->drawMenuExtension(menu, section); };
    // The world editor writes in every workspace that shows it (Inspect's gizmo is Edit's, folded in); only a task that
    // holds the writer makes it read-only (below).
    panel_->editor.readOnly = false;
    if (inspect_ != nullptr) {
        inspect_->update(std::chrono::steady_clock::now());
        serviceDraftControls();
        if (edit_ != nullptr) {
            edit_->update(std::chrono::steady_clock::now());
        }
        serviceInspectCapture();
        if (render_ != nullptr) { // ADR-2398: every frame, so a queue goes on while the person is elsewhere
            render_->update(std::chrono::steady_clock::now());
            serviceRenderCapture();
        }
        serviceEditCapture();
        host.find = [this](char prefix, const std::string& text) {
            inspect_->find(prefix, text, std::chrono::steady_clock::now());
        };
        host.found = [this] {
            ui::shell::PaletteFound f;
            const ui::inspect::InspectModel& m = inspect_->model();
            f.available = store_->session.projectOpen();
            f.pending = m.findPending();
            f.prefix = m.foundPrefix();
            f.forText = m.foundFor();
            f.matched = m.foundMatched();
            for (const ui::inspect::FoundItem& item : m.found()) {
                ui::shell::PaletteItem row;
                row.kind = f.prefix == '@' ? ui::shell::PaletteKind::Node : ui::shell::PaletteKind::Asset;
                row.id = item.id;
                row.label = item.label;
                row.detail = item.detail;
                f.items.push_back(std::move(row));
            }
            return f;
        };
        host.choose = [this](const ui::shell::PaletteItem& item) {
            if (item.kind == ui::shell::PaletteKind::Node) {
                inspect_->revealNode(item.id);
                log::info("inspect: go to node '{}'", item.id);
            } else if (item.kind == ui::shell::PaletteKind::Asset) {
                inspect_->openAsset(item.id);
                log::info("inspect: go to asset '{}'", item.id);
            }
        };
    }
    host.drawAdvanced = [this, &stats](ImGuiID dockspace, bool rebuild) {
        panel_->drawAdvanced(*engine_, stats, dockspace, rebuild);
    };
    // C0.3: the project bar's usage meter, beside the account menu: the active account's last report, read at most once
    // a second (the usage file is a small JSON the control plane rewrites on every rate_limit_event).
    if (claudeAccounts_ != nullptr && host.now - usageReadAt_ >= std::chrono::seconds(1)) {
        usageReadAt_ = host.now;
        const std::string active = claudeAccounts_->settings().activeAccount;
        const claude::AccountRecord* record = claudeAccounts_->settings().find(active);
        usageMeter_ = ui::shell::usageMeterFrom(
            ui::workspace::claude::bound(), active, record != nullptr ? record->label : std::string{},
            active.empty() ? std::nullopt
                           : ui::workspace::claude::usage(ai_.get(), claudeAccounts_->prefsDir(), active),
            std::chrono::system_clock::now(), store_->prefs.manualOnly);
        if (geminiInUse) {
            usageMeter_ = ui::shell::usageMeterFrom(ui::workspace::claude::bound(), "gemini", "Your Google account",
                                                    ui::workspace::claude::usage(ai_.get(), claudeAccounts_->prefsDir(), "gemini"),
                                                    std::chrono::system_clock::now(), store_->prefs.manualOnly, "Antigravity CLI");
        }
    }
    host.usageMeter = usageMeter_;
    // ADR-2360: the kit's one image cache, made once the device exists; it uploads finished decodes once a frame.
    if (imageCache_ == nullptr && context_ != nullptr) {
        imageCache_ = std::make_unique<ui::kit::ImageCache>(ui::kit::makeGpuTextureSink(*context_));
    }
    if (imageCache_ != nullptr) {
        imageCache_->pump();
    }
    if (viewerImageCache_ == nullptr && context_ != nullptr) {
        // The result viewer's pictures: 1920 x 1080 slots (six in a 4096 atlas), so A, B and a few more stay resident.
        ui::kit::ImageCache::Options viewerOptions;
        viewerOptions.atlas = 4096;
        viewerOptions.slotWidth = 1920;
        viewerOptions.slotHeight = 1080;
        viewerOptions.uploadsPerFrame = 2;
        viewerImageCache_ = std::make_unique<ui::kit::ImageCache>(viewerOptions, ui::kit::makeGpuTextureSink(*context_));
    }
    if (viewerImageCache_ != nullptr) {
        viewerImageCache_->pump();
    }
    if (render_ != nullptr) {
        render_->host.images = imageCache_.get();
    }
    if (create_ != nullptr) {
        create_->images = imageCache_.get();
        create_->viewerImages = viewerImageCache_.get();
        if (clipTextures_ == nullptr && context_ != nullptr) {
            clipTextures_ = ui::kit::makeGpuTexturePool(*context_);
        }
        if (!create_->clipSink) {
            create_->clipSink = [this]() -> std::unique_ptr<ui::kit::TextureSink> {
                return clipTextures_ != nullptr ? clipTextures_->acquire() : nullptr;
            };
            // ADR-2360: the viewer's mode is the person's.
            create_->viewer().state().mode =
                ui::workspace::modeFromName(settings_.reviewViewMode).value_or(ui::workspace::ViewMode::Single);
            // ADR-3379: the clip's sound. A scripted run opens no device.
            ui::workspace::ResultViewer& viewer = create_->viewer();
            const bool scripted = !options_.e2eFilter.empty() || options_.captureUi.has_value() || !options_.uiScript.empty();
            viewer.sound().makeOutput = [scripted] {
                return std::make_unique<audio::AudioPlayer>(scripted ? audio::AudioPlayer::Output::Pulled
                                                                     : audio::AudioPlayer::Output::Speakers);
            };
            viewer.soundOn = settings_.clipSound;
            viewer.soundChanged = [this](bool on) {
                settings_.clipSound = on;
                saveSettings();
            };
            viewer.mayBeHeard = [this] {
                return !(store_ != nullptr && (store_->show.active || store_->show.performanceMode)) &&
                       !projection_.active() && !(takes_ != nullptr && takes_->recording());
            };
            viewer.songPlaying = [this] { return engine_ != nullptr && engine_->isPlaying(); };
            viewer.hushSong = [this](bool on) {
                if (engine_ != nullptr && engine_->player() != nullptr) {
                    engine_->player()->setHushed(on);
                }
            };
        }
        create_->update(); // every frame, whichever workspace shows: the journal, the agents slice, the project reset
        // ADR-2360: the viewer's mode is the person's, kept between sessions.
        if (const char* mode = ui::workspace::modeName(create_->viewer().state().mode); settings_.reviewViewMode != mode) {
            settings_.reviewViewMode = mode;
            saveSettings();
        }
        host.drawWorkspace = [this](ui::shell::WorkspaceId id, ImGuiID dockspace, bool rebuild) {
            if (id == ui::shell::WorkspaceId::Create) {
                create_->draw(dockspace, rebuild);
                return true;
            }
            if (id == ui::shell::WorkspaceId::Inspect && inspect_ != nullptr) { // ADR-2365 (A3)
                inspect_->draw(dockspace, rebuild);
                return true;
            }
            if (id == ui::shell::WorkspaceId::Render && render_ != nullptr) { // ADR-2398 (E-11)
                render_->draw(dockspace);
                return true;
            }
            if (id == ui::shell::WorkspaceId::Setup && setup_ != nullptr) { // ADR-2426 (F-8)
                setup_->draw(dockspace);
                return true;
            }
            if (id == ui::shell::WorkspaceId::Perform && perform_ != nullptr) { // ADR-2416 (F-3)
                perform_->draw(dockspace);
                return true;
            }
            // ADR-2275 (A1): Overview.
            return projectUi_ != nullptr && ui::studio::drawProjectWorkspace(*projectUi_, *store_, projectSurfaceHost(), id, dockspace);
        };
    }
    if (projectUi_ != nullptr) {
        if (const auto landing = projectUi_->takeLanding()) {
            shell_.landCreated(*store_, *landing); // a project the person just created lands in Create (Edit, manual-only)
        }
    }
    if (projectUi_ != nullptr) {
        host.banners = ui::studio::projectBanners(*projectUi_, *store_, projectSurfaces_); // the shell's strip
    }
    // ADR-3413: an export is an item in the status bar while it runs, and a notification when it has ended.
    const exporting::State exportState = exporting::Exporter::shared().state();
    host.exporting = ui::studio::exportStatus(exportState);
    host.openExporting = [this] { projectSurfaces_.exportWanted = true; };
    if (!exportState.running && exportState.id != seenExport_) {
        seenExport_ = exportState.id;
        if (const ui::studio::ExportEnd end = ui::studio::exportEnd(exportState); !end.title.empty()) {
            ui::studio::Notification n;
            n.severity = end.ok ? ui::studio::Severity::Success : ui::studio::Severity::Error;
            n.title = end.title;
            n.body = end.body;
            n.source = "Project";
            n.actionCommand = end.ok ? "file.show_exported" : "";
            n.overShow = true;
            (void)store_->notify(std::move(n), host.now);
        }
    }
    // C1, the one-writer guard: while an agent task holds the writer the legacy panels draw disabled and the viewport
    // editor is read-only. No banner: one that came and went with every task moved the whole window (owner,
    // 2026-12-07). The status bar's agent item says Claude is working and opens Create, whose Send button is Stop while it runs, and a
    // refused edit raises the notice below.
    const bool writerHeld = store_->agents.writer() != nullptr;
    engine_->setAgentWriter(writerHeld); // ADR-3342: what is played meanwhile is kept apart from the project
    panel_->writeLocked = writerHeld;
    panel_->editor.readOnly = panel_->editor.readOnly || writerHeld;
    // Every refused edit raises one notice (the keyboard and the menus reach the edit system, which counts them).
    if (const std::uint64_t refused = edits_.refusedWrites() + operatorClient_->refusedWrites();
        refused != seenRefusedWrites_) {
        seenRefusedWrites_ = refused;
        ui::studio::Notification n;
        n.severity = ui::studio::Severity::Warning;
        n.title = ui::studio::writerRefusal(store_->agents);
        if (n.title.empty()) {
            n.title = "The edit was refused while a task held the project.";
        }
        n.source = "Studio";
        (void)store_->notify(std::move(n), host.now);
    }
    host.revealPanel = [this](std::string_view id) { panel_->revealPanel(id); };
    host.recentProjects = panel_->recentProjects;
    for (const auto& [topic, title] : {std::pair{"start/welcome", "Help Contents"},
                                       std::pair{"start/how-it-works", "How AV Gen Works"},
                                       std::pair{"start/interface", "The Interface"},
                                       std::pair{"reference/keyboard-shortcuts", "Keyboard Shortcuts"},
                                       std::pair{"modulation/recipes", "Modulation Recipes"},
                                       std::pair{"troubleshooting/index", "Troubleshooting"},
                                       std::pair{"performance/diagnosis", "Performance Guide"}}) {
        host.helpTopics.push_back({topic, title});
    }
    host.openRecent = [this](const std::filesystem::path& p) {
        if (panel_->onOpenRecent) {
            panel_->onOpenRecent(p);
        }
    };
    host.openHelp = [this](const std::string& topic) { panel_->openHelpTopic(topic); };
    host.drawSettings = [this] { panel_->settings.draw(*engine_); };

    ui::shell::FrameFacts facts;
    facts.fps = static_cast<float>(stats.fps);
    facts.frameMs = stats.frameIntervalMs;
    facts.cpuMs = stats.cpuFrameMs;
    facts.gpuMs = stats.gpuFrameMs;
    facts.width = stats.width;
    facts.height = stats.height;
    facts.sceneWidth = stats.sceneWidth;
    facts.sceneHeight = stats.sceneHeight;
    facts.draws = stats.drawCalls;
    facts.triangles = stats.triangles;
    facts.adapter = stats.adapter + " (" + stats.backend + ")";
    const app::TransportSnapshot snapshot = engine_->transport().snapshot();
    facts.playhead = panel_->transport.format(snapshot, snapshot.positionSeconds);
    facts.playing = snapshot.playing();
    facts.message = panel_->statusMessage();
    facts.pausedForSpeed = profilePaused_;
    facts.playingLine = playingStatusLine();
    playingLineShown_ = facts.playingLine;
    facts.saving = engine_->savePending();
    shell_.draw(host, facts);
    about_.draw(shell_.modals(), aboutFacts());
    whatsNew_.draw(shell_.modals());
    drawTakePlayback();
    if (perform_ != nullptr) {
        perform_->drawSheets(); // the Go-live sheet and the end-of-show question; never over Perform itself
    }
}

// ADR-2272: the project experience on the operator session. Its flows call the engine only through `operatorClient_`;
// the hooks are the Application bookkeeping a project that became current needs (the same as rememberProject's
// callers do) and the outputs written before a save. The File commands, Open Recent and the Examples menu run
// through it; the shell lands projects by its rules.
void Application::initProjectExperience() {
    if (operatorClient_ == nullptr || store_ == nullptr || panel_ == nullptr) {
        return;
    }
    ui::studio::ProjectSettings settings;
    if (const char* home = std::getenv("HOME"); home != nullptr) {
        settings.home = home;
    }
    settings.manualOnly = settings_.studio.manualOnly;
    ui::studio::ProjectHooks hooks;
    hooks.becameCurrent = [this](const std::filesystem::path& path) {
        dirtyTouches_.restart();
        rememberProject(path);
        refreshWindowTitle();
    };
    hooks.beforeWrite = [this] {
        // ADR-3351: before Studio's own save at the end of a request, the person's last save is kept.
        if (std::exchange(requestSavePending_, false) && autosaver_ != nullptr) {
            autosaver_->keepBeforeRequestSave();
        }
        storeOutputsToProject();
    };
    // The person's Save is written off the frame.
    hooks.saveOffFrame = [this] {
        if (operator_ != nullptr) {
            operator_->session().deferNextSave();
        }
    };
    hooks.saveInFlight = [this] { return engine_->pendingSaveTicket(); };
    hooks.dirtyNow = [this] { return engine_->revisions().dirty(); };
    // ADR-3351: the recovery copy of a run that ended early.
    hooks.recoveryFor = [this](const std::filesystem::path& file) -> std::filesystem::path {
        const std::filesystem::path elsewhere = settingsPath_.parent_path() / "recovery";
        for (const bool beside : {true, false}) {
            const std::filesystem::path copy = autosave::recoveryFile(file, beside, elsewhere);
            if (autosave::offerRecovery(copy, file)) {
                return copy;
            }
        }
        return {};
    };
    hooks.leftOut = [this] { // ADR-3500
        std::vector<ui::studio::LeftOut> out;
        if (engine_->arrivedFromElsewhere()) {
            for (Engine::LeftOut& l : engine_->leftOut(currentShowState().active)) {
                out.push_back({std::move(l.kind), std::move(l.name), std::move(l.file), std::move(l.detail)});
            }
        }
        return out;
    };
    hooks.allowLeftOut = [this](const std::string& kind) { return allowLeftOut(kind); };
    hooks.projectGone = [this] { return engine_->projectGone() ? engine_->projectGoneMessage() : std::string(); };
    hooks.followProject = [this] { return followProject(); };
    hooks.newerVersionOf = [](const std::filesystem::path& file) {
        const auto doc = readJsonFile(file); // ADR-3068: kept for the open that follows
        return doc != nullptr ? updates::savedByNewer(*doc, api::version().engine) : std::string();
    };
    hooks.adoptRecovered = [this](const std::filesystem::path& project) { engine_->adoptRecovered(project); };
    hooks.setAside = [](const std::filesystem::path& project, const std::filesystem::path& copy) {
        // Kept with the earlier versions, so passing it over loses nothing.
        if (auto kept = autosave::keepVersion(project.parent_path(), autosave::Kind::Autosave, {copy})) {
            std::error_code ec;
            std::filesystem::remove(copy, ec);
            autosave::prune(project.parent_path());
        } else {
            log::warn("autosave: {}", kept.error().message);
        }
    };
    // ADR-2662: the folder the person chose in New Project's (or Save As's) native chooser becomes writable for the
    // person's session, and only theirs.
    hooks.allowFolder = [this](const std::filesystem::path& folder) { return allowPersonsFolder(folder); };
    hooks.currentOpenRecord = [this] {
        ui::studio::OpenRecord rec;
        rec.warnings = engine_->projectWarnings();
        nlohmann::json list = nlohmann::json::array();
        for (const auto& u : engine_->unresolvedReferences()) {
            list.push_back({{"kind", u.kind}, {"pointer", u.pointer}, {"path", u.path}, {"reason", u.reason}});
        }
        rec.unresolved = std::move(list);
        return rec;
    };
    hooks.showActiveNow = [this] {
        return (host_ != nullptr ? host_->local().showState() : currentShowState()).active;
    };
    hooks.otherActor = [this] {
        const auto task = ai_ != nullptr ? ai_->currentTask() : nullptr;
        return task != nullptr && !task->finished() ? std::string("the assistant") : std::string();
    };
    // ADR-3072: Studio's opens are prepared on a worker first (ProjectHooks::prepareOpen).
    hooks.prepareOpen = [this](const std::filesystem::path& path, std::function<void(bool)> then) {
        if (!backgroundOpenEnabled() || engine_ == nullptr || !isProjectDocument(path)) {
            then(false);
            return;
        }
        if (studioPrepare_ != nullptr) {
            // Not reachable through the flows (Opening gates every lifecycle action); said rather than stranded.
            studioPrepare_->cancel();
            retiredPrepares_.push_back(std::move(studioPrepare_));
            if (auto earlier = std::move(studioOpenThen_)) {
                earlier(false);
            }
        }
        openRequestedAt_ = std::chrono::steady_clock::now();
        studioPrepareGeneration_ = engine_->projectGeneration();
        studioPrepareRevision_ = engine_->revisions().project;
        studioOpenThen_ = std::move(then);
        studioPrepare_ = std::make_unique<ProjectPrepare>(path);
    };
    hooks.openingStage = [this] {
        return studioPrepare_ != nullptr ? studioPrepare_->progress().stage : std::string();
    };
    hooks.now = [] {
        return static_cast<std::int64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
                .count());
    };
    std::vector<std::filesystem::path> exampleFiles;
    for (const ExampleInfo& ex : bundledExamples_) {
        exampleFiles.push_back(ex.file);
    }
    homeFiles_ = std::make_unique<ui::studio::HomeFiles>(platform::preferencesDirectory() / "project-pictures");
    {
        std::vector<std::filesystem::path> known;
        for (const RecentEntry& e : recent_.entries()) {
            known.push_back(e.path);
        }
        homeFiles_->tidy(known);
    }
    hooks.presence = [this](const RecentEntry& e) { return homeFiles_->presence(e); };
    hooks.recentMoved = [this](const std::filesystem::path& from, const std::filesystem::path& to) { homeFiles_->moved(from, to); };
    hooks.recentRemoved = [this](const std::filesystem::path& file) { homeFiles_->removed(file); };
    projectUi_ = std::make_unique<ui::studio::ProjectController>(*operatorClient_, *store_, recent_,
                                                                 std::move(exampleFiles), std::move(settings),
                                                                 std::move(hooks));
    shell_.landing.setRule(projectUi_->landingRule());

    // The File commands are the project flows (ADR-2294's registry): one path each, no legacy alias.
    namespace cmd = ui::shell::cmd;
    const auto gate = [this](ui::studio::ActionGate ui::studio::AppState::*which) {
        return [this, which] {
            const ui::studio::ActionGate g = projectUi_ != nullptr ? projectUi_->appState().*which
                                                                   : ui::studio::ActionGate{false, "starting"};
            return g.enabled ? ui::session::Gate::ok()
                             : ui::session::Gate{ui::session::GateState::Disabled, g.reason, {}};
        };
    };
    using ui::studio::AppState;
    commands_.rebind(cmd::kNewProject, [this] { ui::studio::openNewProjectSheet(projectSurfaces_); },
                     gate(&AppState::newProject));
    commands_.rebind(cmd::kOpenProject, [this] {
        window_->openFileDialog(platform::Window::DialogKind::Any, [this](std::string path) {
            if (!path.empty()) {
                (void)projectUi_->open(path);
            }
        });
    }, gate(&AppState::open));
    commands_.onRefused = [this](const ui::shell::Command&, const ui::session::Gate&) {
        projectUi_->sayNotSaved(); // the app's own reason: a command gate's wording is for a tooltip
    };
    commands_.rebind(cmd::kSaveProject, [this] {
        if (projectUi_->appState().scratch) {
            ui::studio::openSaveAsSheet(projectSurfaces_, "Untitled");
        } else {
            (void)projectUi_->save();
        }
    }, [this] {
        const ui::studio::AppState s = projectUi_->appState();
        const ui::studio::ActionGate g = s.scratch ? s.saveAs : s.save;
        return g.enabled ? ui::session::Gate::ok() : ui::session::Gate{ui::session::GateState::Disabled, g.reason, {}};
    });
    commands_.rebind(cmd::kSaveProjectAs, [this] {
        const std::string name = projectUi_->appState().name;
        ui::studio::openSaveAsSheet(projectSurfaces_, name.empty() ? std::string("Untitled") : name + " copy");
    }, gate(&AppState::saveAs));
    commands_.rebind(cmd::kExportProject, [this] {
        ui::studio::openExportSheet(projectSurfaces_, *projectUi_, exporting::usedFiles(*engine_));
    }, [this, saveAs = gate(&AppState::saveAs)] {
        if (exporting::Exporter::shared().state().running) {
            return ui::session::Gate{ui::session::GateState::Disabled, "A copy is being exported", {}};
        }
        return saveAs();
    });
    ui::shell::Command shown; // what the notification of a finished export offers
    shown.id = "file.show_exported";
    shown.label = "Show Exported Copy in Finder";
    shown.category = "File";
    shown.help = "the copy the last Export for Sharing made";
    shown.gate = [] {
        return exporting::Exporter::shared().state().report
                   ? ui::session::Gate::ok()
                   : ui::session::Gate{ui::session::GateState::Disabled, "Nothing has been exported yet", {}};
    };
    shown.run = [] {
        if (const auto done = exporting::Exporter::shared().state(); done.report) {
            revealFile(done.report->item);
        }
    };
    if (auto r = commands_.add(shown); !r) {
        log::warn("studio: {}", r.error().message);
    }
    ui::shell::Command close;
    close.id = "file.close_project";
    close.label = "Close Project";
    close.category = "File";
    close.menu = "File";
    close.section = 0;
    close.help = "close the project and go Home";
    if (const auto chord = ui::shell::KeyChord::parse("Cmd+Shift+W")) {
        close.keys = {*chord};
    }
    close.run = [this] { (void)projectUi_->close(); };
    close.gate = gate(&AppState::close);
    if (auto r = commands_.add(close); !r) {
        close.keys.clear(); // the chord is taken in this build: the menu item and the palette still reach it
        if (auto again = commands_.add(close); !again) {
            log::warn("studio: {}", again.error().message);
        }
    }
    ui::shell::Command import;
    import.id = "file.import";
    import.label = "Import into Project...";
    import.category = "File";
    import.menu = "File";
    import.section = 2;
    import.help = "copy a model, environment, texture or audio file into this project";
    import.run = [this] {
        window_->openFileDialog(platform::Window::DialogKind::Any, [this](std::string path) {
            if (!path.empty()) {
                ui::studio::ImportRequest r;
                r.files = {path};
                (void)projectUi_->importFiles(std::move(r));
            }
        });
    };
    import.gate = gate(&AppState::import);
    if (auto r = commands_.add(import); !r) {
        log::warn("studio: {}", r.error().message);
    }
    // Open Recent and Go to Anything's recent projects open through the controller.
    panel_->onOpenRecent = [this](const std::filesystem::path& path) { (void)projectUi_->openRecent(path); };
    panel_->earlierVersions = [this] {
        std::vector<std::string> names;
        if (!engine_->projectPath().empty()) {
            for (const autosave::Version& v : autosave::versions(engine_->projectPath().parent_path())) {
                names.push_back(v.name);
            }
        }
        return names;
    };
    panel_->onRestoreVersion = [this](const std::string& name) { restoreVersion(name); };

    panel_->settings.onManualOnlyChanged = [this](bool on) {
        if (projectUi_ != nullptr) {
            projectUi_->setManualOnly(on);
        }
    };
}

ui::studio::SurfaceHost Application::projectSurfaceHost() {
    ui::studio::SurfaceHost host;
    host.pickProjectFile = [this](std::function<void(std::string)> done) {
        window_->openFileDialog(platform::Window::DialogKind::Any, std::move(done));
    };
    host.pickAudioFiles = [this](std::function<void(std::vector<std::string>)> done) {
        window_->openFilesDialog(std::move(done), platform::Window::DialogKind::Audio);
    };
    host.pickImportFile = [this](std::function<void(std::string)> done) {
        window_->openFileDialog(platform::Window::DialogKind::Any, std::move(done));
    };
    host.pickFolder = [this](const std::filesystem::path& startIn, std::function<void(std::string)> done) {
        window_->chooseFolderDialog(std::move(done), startIn.string());
    };
    host.revealInFinder = [](const std::filesystem::path& file) { revealFile(file); };
    host.copyText = [](const std::string& text) { ImGui::SetClipboardText(text.c_str()); };
    host.exportProject = [this](const std::filesystem::path& target, const exporting::Boxes& boxes, bool replace) -> Result<void> {
        auto scratch = exporting::Scratch::make();
        if (!scratch) {
            return std::unexpected(scratch.error());
        }
        storeOutputsToProject();
        auto order = exporting::prepare(*engine_, target, boxes, replace, (*scratch)->folder());
        if (!order) {
            return std::unexpected(order.error());
        }
        return exporting::Exporter::shared().start(std::move(*order), std::move(*scratch));
    };
    host.openSettings = [this] {
        panel_->settings.show(ui::SettingsPanel::Section::General);
        shell_.openSettings();
    };
    host.openHelp = [this] { panel_->openHelpTopic("start/welcome"); };
    host.continueWithoutProject = [this] {
        store_->setScratch(true);
        (void)store_->setWorkspace(ui::shell::WorkspaceId::Advanced);
    };
    if (render_ != nullptr) {
        host.results = [this] { return render_->overviewResults(); };
        host.openResult = [this](const std::string& job) { render_->host.review({.a = job}); };
    }
    host.images = imageCache_.get();
    host.largeImages = viewerImageCache_.get();
    host.projectPicture = [this](const std::filesystem::path& project) {
        ui::kit::Picture plain{.mark = ui::kit::icon::kBox};
        const auto shown = homeFiles_->picture(project);
        return shown && homeImageCache_ != nullptr ? ui::kit::pictureOf(homeImageCache_->get(shown->file, shown->version), plain.mark) : plain;
    };
    host.modals = &shell_.modals();
    return host;
}

// After the shell: Home, the banners and the sheets. Overview is drawn by the shell's workspace hook.
void Application::drawProjectExperience() {
    if (projectUi_ == nullptr || store_ == nullptr || window_ == nullptr) {
        return;
    }
    serviceHomeFiles();
    ui::studio::drawProjectSurfaces(*projectUi_, *store_, projectSurfaces_, projectSurfaceHost());
}

// Home's own pictures (ADR-3453): uploaded while Home shows, and made of the open project's newest result.
void Application::serviceHomeFiles() {
    homeFiles_->pump();
    if (!store_->session.projectOpen()) {
        if (homeImageCache_ == nullptr && context_ != nullptr) {
            ui::kit::ImageCache::Options o;
            o.atlas = 2560;
            o.slotWidth = ui::studio::HomeFiles::kWidth;
            o.slotHeight = ui::studio::HomeFiles::kHeight;
            homeImageCache_ = std::make_unique<ui::kit::ImageCache>(o, ui::kit::makeGpuTextureSink(*context_));
        }
        if (homeImageCache_ != nullptr) {
            homeImageCache_->pump();
        }
        return;
    }
    // Not during a show: reading a video is work.
    if (render_ == nullptr || store_->show.active || store_->show.performanceMode || store_->session.project.file.empty()) {
        return;
    }
    for (const ui::studio::OverviewResult& one : render_->overviewResults().latest) {
        if (!one.picture.empty()) {
            homeFiles_->keep(store_->session.project.file, one.picture, one.version);
            break;
        }
    }
}

void Application::restoreVersion(const std::string& name) {
    const std::filesystem::path file = engine_->projectPath();
    if (file.empty()) {
        return;
    }
    requestClose(
        ui::CloseIntent::OpenProject,
        [this, file, name] {
            if (autosaver_ != nullptr) {
                autosaver_->flush();
            }
            const std::filesystem::path folder = file.parent_path();
            const std::filesystem::path scene = folder / (file.stem().string() + ".scene.json");
            std::string failed = "that version is no longer there";
            for (const autosave::Version& v : autosave::versions(folder)) {
                if (v.name != name) {
                    continue;
                }
                const std::lock_guard files(engine_->fileGuard()->mutex);
                ++engine_->fileGuard()->writes;
                // What is there now is kept first, so this can be undone the same way.
                auto kept = autosave::keepVersion(folder, autosave::Kind::Saved, {file, scene});
                if (!kept) {
                    failed = kept.error().message;
                } else if (auto r = autosave::restore(folder, v); !r) {
                    failed = r.error().message;
                } else {
                    failed.clear();
                }
                break;
            }
            if (failed.empty()) {
                beginOpen(file);
            } else if (panel_ != nullptr) {
                panel_->setStatus(failed);
            }
        },
        file);
}

// Why the open project is not followed to its new name yet: something works with files under the old one. Empty: nothing does.
std::string Application::workInProject() const {
    if (watching_ != nullptr) {
        return "the take has played";
    }
    if (takes_ != nullptr && takes_->recording()) {
        return "the recording ends";
    }
    if ((host_ != nullptr ? host_->local().showState() : currentShowState()).active || store_->show.performanceMode) {
        return "the show stops";
    }
    if (ai_ != nullptr && ai_->taskActive()) {
        return "the assistant's request ends";
    }
    if (exporting::Exporter::shared().state().running) {
        return "the copy has been exported";
    }
    if (pendingOpen_ || engine_->savePending() || store_->session.transaction.has_value()) {
        return "the change being made is finished";
    }
    for (const ui::session::JobEntry& e : store_->jobs.jobs) {
        // The engine host's renders go along by themselves; any other job reads and writes where it was told to.
        if (!e.job.finished() && !e.job.tool.starts_with("render.") && !e.job.tool.starts_with("shader.") &&
            !e.job.tool.starts_with("rehearsal.")) {
            return "the running job ends";
        }
    }
    return {};
}

ui::studio::ProjectHooks::Followed Application::followProject() {
    if (!engine_->renamePending()) {
        engine_->setFollowsWhen({});
        return {};
    }
    if (std::string waits = workInProject(); !waits.empty()) {
        engine_->setFollowsWhen(waits);
        return {.move = {}, .waits = std::move(waits)};
    }
    engine_->setFollowsWhen({});
    const std::filesystem::path was = engine_->projectPath();
    const std::optional<FolderMove> move = engine_->followRename();
    if (!move) {
        return {};
    }
    const std::filesystem::path file = engine_->projectPath();
    if (autosaver_ != nullptr) {
        autosaver_->moved(*move);
    }
    if (cleanup_ != nullptr) {
        cleanup_->moved(*move);
    }
    (void)allowPersonsFolder(file.parent_path());
    operator_->session().jobTable()->projectMoved(*move);
    if (ai_ != nullptr) {
        ai_->session().jobTable()->projectMoved(*move);
    }
    jobFeed_.readAgain();
    if (recent_.relocate(was, file)) {
        if (auto r = recent_.save(); !r) {
            log::warn("recent files: {}", r.error().message);
        }
        panel_->recentProjects = recent_.presentPaths();
        homeFiles_->moved(was, file);
    }
    bool settingsChanged = false;
    if (setList_.relocate(was, file)) {
        settings_.live.setList = setList_.toPaths();
        settingsChanged = true;
    }
    if (std::string rung = liveRungProject_; move->apply(rung)) {
        if (auto kept = settings_.live.lastRung.extract(liveRungProject_); !kept.empty()) {
            settings_.live.lastRung[rung] = kept.mapped();
            settingsChanged = true;
        }
        liveRungProject_ = std::move(rung);
    }
    if (settingsChanged) {
        saveSettings();
    }
    if (create_ != nullptr) {
        create_->projectMoved(*move);
    }
    if (render_ != nullptr) {
        render_->projectMoved(*move);
    }
    refreshWindowTitle();
    return {.move = move, .waits = {}};
}

void Application::serviceAutosave() {
    if (watching_ != nullptr) {
        return; // what is in the engine is the take's
    }
    const bool scripted = options_.frames >= 0 || !options_.uiScript.empty() || options_.captureUi ||
                          !options_.uiAb.empty() || options_.liveProfile.enabled || options_.headless;
    if (engine_ == nullptr || window_ == nullptr || settingsPath_.empty() || (scripted && !autosaveInScripted_)) {
        return;
    }
    if (autosaver_ == nullptr) {
        autosaver_ = std::make_unique<Autosaver>(*engine_, settingsPath_.parent_path() / "recovery");
    }
    Autosaver::Conditions c;
    c.enabled = settings_.studio.autosave;
    c.intervalSeconds =
        autosaveSecondsForTest_ > 0.0 ? autosaveSecondsForTest_ : settings_.studio.autosaveMinutes * 60.0;
    c.now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const std::shared_ptr<ai::AgentTask> task = ai_ != nullptr ? ai_->currentTask() : nullptr;
    c.request = task != nullptr && !task->finished();
    // The live answer: the store's copy of the show state trails it by a frame.
    c.show = (host_ != nullptr ? host_->local().showState() : currentShowState()).active ||
             (store_ != nullptr && store_->show.performanceMode);
    const ui::studio::Hands hands = ui::studio::handsNow();
    c.held = hands.held;
    // An edit open through the session: its values are in the project, and Escape would take them back.
    c.editing = store_ != nullptr && store_->session.transaction.has_value();
    // A due write waits for a quiet moment (nothing playing, no input for two seconds), for a bounded time.
    if (hands.input) {
        lastInputSeconds_ = c.now;
    }
    c.busy = engine_->isPlaying() || c.now - lastInputSeconds_ < 2.0;
    const std::filesystem::path file = engine_->projectPath();
    if (!file.empty()) {
        c.writable = ::access(file.parent_path().c_str(), W_OK) == 0;
        const std::filesystem::path normal = file.lexically_normal();
        for (const std::filesystem::path& folder : autosaveAppContent_) {
            const std::filesystem::path under = normal.lexically_relative(folder);
            c.example = c.example || (!under.empty() && *under.begin() != "..");
        }
    }
    if (!neverSavedOffered_ && projectUi_ != nullptr && file.empty()) {
        neverSavedOffered_ = true;
        // Moved aside first: this run writes a copy of its own under the first name.
        const std::filesystem::path folder = settingsPath_.parent_path() / "recovery";
        const std::filesystem::path previous = folder / "untitled-previous.recovery.json";
        std::error_code ec;
        std::filesystem::rename(autosave::recoveryFile({}, false, folder), previous, ec);
        if (!ec) {
            (void)projectUi_->offerNeverSaved(previous);
        }
    }
    autosaver_->service(c);
    if (std::optional<std::string> notice = autosaver_->takeNotice()) {
        log::warn("autosave: {}", *notice);
        if (store_ != nullptr) {
            store_->notify({.severity = ui::studio::Severity::Warning, .title = *notice, .source = "Project"}, std::chrono::steady_clock::now());
        }
    }
}

void Application::serviceCleanup() {
    const bool scripted = options_.frames >= 0 || !options_.uiScript.empty() || options_.captureUi || !options_.uiAb.empty() ||
                          options_.liveProfile.enabled || options_.headless;
    if (engine_ == nullptr || window_ == nullptr || store_ == nullptr || settingsPath_.empty() || (scripted && !cleanupQuietForTest_)) {
        return;
    }
    if (cleanup_ == nullptr) {
        // The click tests work on a project of their own: a copy that does not say what it has open is not on it.
        const bool countUnknown = options_.e2eFilter.empty();
        cleanup_ = std::make_unique<cleanup::CleanupHost>(
            *engine_, edits_, assets::sharedTextureCacheDir(platform::cacheDirectory()), [countUnknown](const std::filesystem::path& project) {
                return [users = std::make_shared<cleanup::ProjectUsers>(project, countUnknown)] { return users->any(); };
            });
    }
    cleanup::CleanupHost::Frame f;
    f.enabled = settings_.studio.cleanup;
    f.level = settings_.studio.cleanupKeep;
    f.now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    f.quietSeconds = cleanupQuietForTest_.value_or(f.quietSeconds);
    f.task = ai_ != nullptr ? ai_->currentTask() : nullptr;
    const std::filesystem::path file = engine_->projectPath();
    if (!file.empty()) {
        f.writable = store_->session.project.open() && store_->session.project.writable &&
                     ::access(file.parent_path().c_str(), W_OK) == 0;
        const std::filesystem::path normal = file.lexically_normal();
        for (const std::filesystem::path& folder : autosaveAppContent_) {
            const std::filesystem::path under = normal.lexically_relative(folder);
            f.writable = f.writable && (under.empty() || *under.begin() == "..");
        }
    }
    const bool show = (host_ != nullptr ? host_->local().showState() : currentShowState()).active || store_->show.performanceMode;
    const bool working = (host_ != nullptr && host_->hasJobs()) ||
                         std::ranges::any_of(store_->jobs.jobs, [](const ui::session::JobEntry& j) { return !api::jobFinished(j.job.state); });
    const ui::studio::Hands hands = ui::studio::handsNow();
    if (hands.input) {
        lastInputSeconds_ = f.now;
    }
    f.away = watching_ != nullptr;
    f.busyWith = show                                        ? "a show is running"
                 : working                                    ? "a render or another job is running"
                 : takes_ != nullptr && takes_->recording()   ? "a take is being recorded"
                 : store_->session.transaction.has_value()    ? "an edit is open"
                                                              : "";
    f.input = hands.held || f.now - lastInputSeconds_ < 2.0;
    cleanup_->frame(f);
    if (create_ != nullptr) {
        create_->cleanups = cleanup_->cleaner().removals();
    }
    if (panel_ != nullptr) {
        panel_->settings.cleanupPaused = cleanup_->cleaner().paused();
    }
}

void Application::serviceIterationAutosave() {
    if (ai_ == nullptr || projectUi_ == nullptr || store_ == nullptr) {
        return;
    }
    const std::shared_ptr<ai::AgentTask> task = ai_->currentTask();
    if (task != nullptr && !task->finished()) {
        // A request is running: whatever it changes is not saved until it ends.
        autosavePending_ = false;
        return;
    }
    if (!autosaveSeen_) {
        // A request that ended before this was first asked (one from an earlier project) is not this one's to save.
        autosaveSeen_ = true;
        autosaveHandled_ = task;
    }
    if (task != nullptr && task != autosaveHandled_) {
        autosaveHandled_ = task; // a request ended since the last frame
        autosavePending_ = true;
    }
    if (!autosavePending_) {
        return;
    }
    if (engine_ == nullptr || !engine_->revisions().dirty()) {
        autosavePending_ = false; // nothing unsaved (the engine's answer: the store's follows it a poll later)
        return;
    }
    requestSavePending_ = true;
    const ui::studio::ProjectController::Autosave asked = projectUi_->autosave();
    if (asked != ui::studio::ProjectController::Autosave::Started) {
        requestSavePending_ = false;
    }
    switch (asked) {
    case ui::studio::ProjectController::Autosave::Started:
    case ui::studio::ProjectController::Autosave::Never:
        autosavePending_ = false;
        break;
    case ui::studio::ProjectController::Autosave::Later:
        break; // another flow is running, a show is live, or the store's flag is a poll behind: asked again next frame
    }
}

bool Application::installScriptedClaude() {
    if (ai_ == nullptr || !options_.aiScript) {
        return false;
    }
    // U-20: the scripted run drives the real bridge -- a `claude` child, the attach endpoint, the relay, the tool
    // runner, the transaction -- with the test build's fake `claude` (tests/tools/fake_claude.cpp) playing the
    // script in place of the model. Every tool it calls is the real tool against the real engine; only the
    // model's judgement is replaced. The fake is found from AVGEN_FAKE_CLAUDE, or in the build's tests/ folder.
    std::error_code ec;
    const std::filesystem::path script = std::filesystem::absolute(*options_.aiScript, ec);
    if (!std::filesystem::is_regular_file(script, ec)) {
        log::error("ai script: cannot open '{}'", options_.aiScript->string());
        return false;
    }
    std::filesystem::path fake;
    if (const char* env = std::getenv("AVGEN_FAKE_CLAUDE"); env != nullptr && *env != '\0') {
        fake = env;
    } else {
        std::filesystem::path dir = executablePath_.parent_path();
        for (int up = 0; up < 4 && !dir.empty() && fake.empty(); ++up, dir = dir.parent_path()) {
            if (const auto candidate = dir / "tests" / "avgen_fake_claude"; std::filesystem::is_regular_file(candidate, ec)) {
                fake = candidate;
            }
        }
    }
    fake = std::filesystem::absolute(fake, ec).lexically_normal();
    if (fake.empty() || !std::filesystem::is_regular_file(fake, ec)) {
        log::error("ai script: the test build's fake claude (avgen_fake_claude) was not found; build the tests, or "
                   "set AVGEN_FAKE_CLAUDE");
        return false;
    }
    // A throwaway account folder: the fake needs no account, and no run of it touches a real one. It lives as long as
    // the PROCESS, not this call: its transcripts are the conversation a later iteration in this run resumes (the
    // scripted request runs before the project opens, and Create adopts the project afterwards -- 114's C0.3
    // capture). Removed in ~Application.
    if (aiScriptConfigDir_.empty()) {
        aiScriptConfigDir_ =
            std::filesystem::temp_directory_path(ec) / fmt::format("avgen-ai-script-{}", ::getpid());
        std::filesystem::create_directories(aiScriptConfigDir_, ec);
    }
    ai::ClaudeSetup setup;
    setup.executable = fake;
    setup.configDir = aiScriptConfigDir_;
    setup.account = "Alex"; // a made-up name: pictures of the app show it
    setup.extraEnvironment = {{"AVGEN_FAKE_CLAUDE_SCRIPT", script.string()}};
    ai_->setClaude(std::move(setup));
    (void)ai_->setAssistant(ai::AssistantKind::Claude); // the script is a `claude`'s, whatever the person uses
    aiEditSink_->setAuthor(ai::assistantWords(ai::AssistantKind::Claude).name);
    log::info("ai: scripted run of {} through {}", script.string(), fake.string());
    return true;
}

int Application::runAiTask() {
    if (ai_ == nullptr) {
        log::error("ai: no control plane in this session");
        return 7;
    }
    if (options_.aiScript && !installScriptedClaude()) {
        return 7;
    }
    const std::string prompt =
        options_.aiPrompt.empty() ? std::string("follow the script") : options_.aiPrompt;
    auto task = ai_->submit(prompt);
    if (!task) {
        log::error("ai: could not start a task");
        return 7;
    }
    log::info("ai: \"{}\"", prompt);
    // This thread is the main thread, so it is the one that must service the queue -- exactly as
    // the frame loop does. Blocking here is correct for a batch flag and is why the flag exists.
    // ADR-2652: no deadline. The run ends when the task does (or Ctrl-C ends the process), as in the app.
    std::size_t reported = 0;
    // A Director proposal waits for the person (ADR-757) and is not a terminal state: a batch run
    // stops there and hands the proposal to the session -- the Director panel shows it, and
    // `--capture-ui` photographs it -- rather than waiting out the deadline and cancelling it.
    const auto waiting = [&] { return task->state() == ai::TaskState::AwaitingApproval; };
    const auto paused = [&] { return task->state() == ai::TaskState::Paused; };
    // A Held task (a decision or a show, U-4) waits for the person too: a batch run stops there and leaves it to the
    // session, whose Create thread draws its card (`--capture-ui` photographs it).
    const auto held = [&] { return task->state() == ai::TaskState::Held; };
    while (!task->finished() && !waiting() && !paused() && !held()) {
        ai_->pump();
        const std::vector<ai::Activity> activities = task->activities();
        for (std::size_t i = reported; i < activities.size(); ++i) {
            const ai::Activity& a = activities[i];
            if (a.kind == ai::ActivityKind::StateChanged) {
                continue;
            }
            log::info("ai: [{}] {}{}{}", ai::activityKindName(a.kind), a.title,
                      a.detail.empty() ? "" : " -- ", a.detail);
        }
        reported = activities.size();
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    ai_->pump();
    if (waiting()) {
        log::info("ai: a plan is proposed and waiting for approval; nothing has been changed");
        return 0;
    }
    if (held()) {
        log::info("ai: held for {}; nothing further runs until the person answers or stops it",
                  task->hold() && task->hold()->reason == ai::TaskHold::Reason::Decision ? "a decision" : "a show");
        return 0;
    }
    if (paused()) {
        // A usage limit, a needed sign-in or an error: a batch run has nobody to resume it, so it stops and undoes.
        const auto pause = task->pause();
        log::error("ai: paused: {}; the request is undone", pause ? pause->message : std::string("usage limit"));
        (void)ai_->stopCurrentTask(false);
        return 7;
    }
    const ai::TaskOutcome outcome = task->outcome();
    for (const std::string& target : outcome.changedTargets) {
        log::info("ai: changed {}", target);
    }
    log::info("ai: {} -- {} tool call(s), {} value(s) changed{}",
              outcome.success ? "completed" : (outcome.cancelled ? "canceled" : "failed"),
              outcome.toolCalls, outcome.changedTargets.size(),
              outcome.rolledBack ? ", rolled back" : "");
    if (!outcome.summary.empty()) {
        log::info("ai: {}", outcome.summary);
    }
    if (!outcome.success) {
        log::error("ai: {}", outcome.error);
        return 7;
    }
    return 0;
}

void Application::syncDirectorSettings() {
    if (engine_ == nullptr) {
        return;
    }
    AutoDirectorSettings& saved = engine_->autoDirector();
    // The engine's copy moved without the panel touching it, which means a project was loaded.
    // Checked first, because a load that lands on the same frame as a slider drag is the load
    // winning: the file is what the author saved and the drag is on a shot that no longer exists.
    if (saved != lastDirectorSync_) {
        cameraDirection_.settings = saved;
        lastDirectorSync_ = saved;
        return;
    }
    // Otherwise the panel moved it, and the project's copy follows. In memory, not to a file: a
    // project is written when somebody asks for it, so there is nothing here to debounce.
    if (cameraDirection_.settings != lastDirectorSync_) {
        saved = cameraDirection_.settings;
        lastDirectorSync_ = cameraDirection_.settings;
    }
}

void Application::serviceClaudeAccounts() {
    ++shellFrames_;
    if (claudeAccounts_ != nullptr && claudeAccounts_->poll()) {
        saveSettings();
    }
    if (gemini_ != nullptr) {
        if (!gemini_->asked() && ai_ != nullptr && ai_->assistant() == ai::AssistantKind::Gemini) {
            gemini_->refresh();
        }
        gemini_->poll();
    }
    // --capture-ui-open: Settings and a sign-in at the first frame; the account menu shortly before the capture, so
    // nothing that lands later (the workspace, a sheet) takes its focus away.
    if (!options_.captureUi || options_.captureUiOpen.empty()) {
        return;
    }
    const std::uint64_t menuFrame =
        static_cast<std::uint64_t>(std::max(2, options_.captureUiFrame - 12));
    for (const std::string& what : options_.captureUiOpen) {
        if (what.starts_with("settings:") && shellFrames_ == 1) {
            const std::string section = what.substr(9);
            static const std::pair<const char*, ui::SettingsPanel::Section> kSections[] = {
                {"general", ui::SettingsPanel::Section::General},
                {"assistant", ui::SettingsPanel::Section::Assistant},
                {"agents", ui::SettingsPanel::Section::Agents},
                {"folders", ui::SettingsPanel::Section::Folders},
                {"live-picture", ui::SettingsPanel::Section::LivePicture},
                {"art-programs", ui::SettingsPanel::Section::ArtPrograms},
                {"filmed-takes", ui::SettingsPanel::Section::FilmedTakes},
                {"privacy", ui::SettingsPanel::Section::Privacy}};
            for (const auto& [name, id] : kSections) {
                if (section == name) {
                    panel_->settings.show(id);
                    shell_.openSettings();
                }
            }
        } else if (what.starts_with("sign-in:") && shellFrames_ == 1 && claudeAccounts_ != nullptr) {
            const std::string label = what.substr(8);
            for (const claude::AccountRecord& a : claudeAccounts_->settings().accounts) {
                if (a.label == label) {
                    if (auto r = claudeAccounts_->signIn(a.id); !r) {
                        log::warn("--capture-ui-open: {}", r.error().message);
                    }
                }
            }
        } else if (what == "status-agent-tip") { // ADR-2450: the status bar's agent tooltip, shown without a pointer
            shell_.showAgentTip();
        } else if (what == "view-menu" && shellFrames_ == menuFrame) {
            shell_.openViewMenu();
        } else if (what.starts_with("menu:") && shellFrames_ == menuFrame) { // a menu-bar menu, open
            shell_.openMenu(what.substr(5));
        } else if (what == "notifications" && shellFrames_ == menuFrame) {
            shell_.openNotifications();
        } else if (what == "palette" && shellFrames_ == menuFrame) {
            shell_.openPalette();
        } else if ((what == "new-project" || what == "new-project-settings") && shellFrames_ == 2) {
            ui::studio::openNewProjectSheet(projectSurfaces_);
        } else if (what == "new-project-settings" && shellFrames_ == 30) {
            projectSurfaceHost().openSettings(); // the sheet's "Choose..." / settings link, as a click would
        } else if (what == "save-as" && shellFrames_ == 2) {
            (void)commands_.invoke(ui::shell::cmd::kSaveProjectAs, shellHost().gates); // with the name the menu would suggest
        } else if (what == "account-menu" && shellFrames_ == menuFrame) {
            shell_.openAccountMenu();
        } else if (what.starts_with("create-") && shellFrames_ == 1 && create_ != nullptr) {
            // C0.3: the Create workspace's details, a results filter, or a scripted message.
            if (!create_->captureOpen(what)) {
                log::warn("--capture-ui-open: unknown Create item '{}'", what);
            }
        }
    }
}

// ADR-3418: the first start of a higher version says so once.
void Application::noticeNewVersion() {
    const std::string& now = api::version().engine;
    std::string& last = settings_.studio.lastVersion;
    if (last == now) {
        return;
    }
    if (ui::shell::versionRose(last, now)) {
        versionBefore_ = last;
        store_->notify({.title = "AV Gen is now " + now, .source = "AV Gen", .actionCommand = ui::shell::cmd::kWhatsNew},
                       std::chrono::steady_clock::now());
    }
    last = now;
    saveSettings();
}

void Application::saveSettings() {
    applyClaudeSettings(); // U-20: an account switch, a new path or a sign-in applies to the assistant's next message
    if (settingsPath_.empty()) {
        return;
    }
    if (panel_) {
        settings_.canvasRenderScale = panel_->canvasRenderScale;
        // ADR-225/ADR-246: the preview's view state is the editor's, and it has to come back.
        // Taken from the panel here rather than written through a pointer by every toolbar widget,
        // for the same reason the render scale is: ImGui writes these flags directly and there is
        // no hook to set a dirty bit in.
        settings_.preview = panel_->preview;
        settings_.viewportCleanView = panel_->editor.cleanView;
        // ADR-320/ADR-225. Same shape and same reason as the two above: the Render panel writes
        // this bool through directly, so it is read back here rather than hooked at the widget.
        //
        // Not written back when `--render-preview` forced it on. A flag owns the session it was
        // given and nothing beyond it: a capture or a benchmark arm that leaves the machine's
        // remembered state different from how it found it is a measurement that changes its own
        // conditions, and the next person's editor opens with an instrument they did not ask for.
        if (!options_.renderPreview) {
            settings_.renderFramePreview = renderPreview_.enabled;
        }
    }
    if (auto r = settings_.save(settingsPath_); !r) {
        log::warn("settings: {}", r.error().message);
    }
}

// ADR-2165: the live renderer, its output mapper and compositor, built from the host's device and shaders, and the
// renderer options the command line set. Moved out of `init` unchanged: the order of every step is the one it had.
Result<void> Application::initLiveRenderer() {
    auto device = host_->ensureDevice();
    if (!device) {
        return std::unexpected(device.error());
    }
    gpu_ = dynamic_cast<GpuRenderBackend*>(*device);
    if (gpu_ == nullptr) {
        return fail("the host's GPU half is not the application's");
    }
    context_ = &gpu_->context();
    shaders_ = &gpu_->shaders();
    if (window_) {
        // ADR-1562: the interface layer first, so the window answers while the renderer's pipelines are built -- a
        // minute, the first time a build's shaders meet a cold Metal cache. ADR-3454: the splash says so.
        context_->configureSurface(window_->pixelWidth(), window_->pixelHeight());
        const std::filesystem::path prefs = platform::preferencesDirectory();
        auto imgui = ui::ImGuiLayer::create(*window_, *context_,
                                            prefs.empty() ? std::filesystem::path{}
                                                          : prefs / "editor-layout.ini");
        if (!imgui) {
            return std::unexpected(imgui.error());
        }
        imgui_ = std::move(*imgui);
        gpu::setPipelineWaitHook([this](const gpu::PipelineCompileProgress& p) { serviceStartWait(p); });
    }
    renderer_ = std::make_unique<rendering::SceneRenderer>(*context_, *shaders_);
    mapper_ = std::make_unique<rendering::OutputMapper>(*context_, *shaders_);
    if (auto r = mapper_->init(); !r) {
        return r;
    }
    if (auto r = renderer_->init(); !r) {
        return std::unexpected(r.error());
    }
    // ADR-360: off unless asked for, and asked for exactly once, here. A seek in the editor keeps
    // the hard pool reset it has always had -- EntityWorld::seek already re-simulates up to 90 s
    // per scrub click and is the measured cause of the app's scrub lag, and this would be a second
    // re-simulation stacked on it.
    renderer_->setParticleWarmUpFrames(options_.particleWarmUpFrames);
    // ADR-2463: a --capture-ui run on a heavy scene (Neon Dreams at Ultra, before the governor steps down) must not put a
    // whole frame in one command buffer: macOS aborts one that runs past its watchdog and drops the process's later
    // submissions, and the capture then reads back transparent black with no GPU error (ADR-2445's mechanism).
    // ADR-3060: and so must every live editor frame. Opening Neon Dreams drew its first frames at Ultra in one command
    // buffer each; macOS aborted one (kIOGPUCommandBufferCallbackErrorHang), ignored the process's next 7,903
    // submissions, and the window froze half-drawn. Split at the pass boundaries with the offline cloud budget, no buffer
    // holds more than a band of march. AVGEN_LIVE_SPLIT_OFF=1 is the A/B arm (the frame as one buffer, as before).
    static const bool liveSplitOff = std::getenv("AVGEN_LIVE_SPLIT_OFF") != nullptr;
    renderer_->setSplitSubmissions(liveSplitsSubmissions(options_.captureUi.has_value(), liveSplitOff));
    // ADR-3064: a cheap march is not waited on every frame (AVGEN_LIVE_MARCH_WAIT=1: every timed march waited, the arm)
    // ADR-3274: a headless run measures the live picture, so it is cut as the live window is
    renderer_->setLiveMarchTiming((!options_.headless || !options_.captureUi) && std::getenv("AVGEN_LIVE_MARCH_WAIT") == nullptr);
    if (!options_.headless) {
        liveFrameCheck_ = std::make_unique<gpu::LiveFrameCheck>(*context_); // ADR-3061
    }
    renderer_->simulation().setCheckpointBudget(options_.simCheckpointMb * 1024ull * 1024ull); // ADR-1119
    // The 2D composition (ADR-083): installed as the renderer's overlay, so it draws over the
    // tone-mapped frame in every path the renderer already has -- window, offline render,
    // screenshot, projection output -- rather than in one of them.
    compositor_ = std::make_unique<rendering::CompositionRenderer>(*context_, *shaders_);
    if (auto r = compositor_->init(); !r) {
        return std::unexpected(r.error());
    }
    compositor_->setTimeline(&renderer_->timeline());
    compositor_->setInputProvider([this] {
        return rendering::CompositionRenderer::Input{&engine_->layers(),
                                                     engine_->timelineClock().seconds};
    });
    renderer_->setOverlay(compositor_.get());
    if (!options_.qualityTier.empty()) {
        rendering::QualityTier tier = rendering::QualityTier::Realtime;
        if (!rendering::qualityTierFromName(options_.qualityTier, tier)) {
            return fail("unknown quality tier '{}' (preview|realtime|high|offline)", options_.qualityTier);
        }
        renderer_->setQuality(tier);
    }
    // ADR-142. Applied after the tier, so `--tier high --quality-arm volumepreview` reads as
    // "High, except for this one reduction" -- which is the comparison a visual gate wants.
    if (!options_.qualityArms.empty()) {
        rendering::QualitySettings settings = renderer_->qualitySettings();
        std::string token;
        std::istringstream stream(options_.qualityArms);
        std::string applied;
        while (std::getline(stream, token, ',')) {
            if (token.empty()) {
                continue;
            }
            if (!rendering::SceneRenderer::setQualityArm(settings, token)) {
                return fail("unknown quality arm '{}' (one of: {})", token,
                            rendering::SceneRenderer::qualityArmNames());
            }
            applied += applied.empty() ? token : "," + token;
            log::info("quality arm '{}': {}", token, rendering::SceneRenderer::qualityArmDescription(token));
        }
        renderer_->setQualitySettings(settings);
    }
    // ADR-1024. Only when asked for on the command line: the editor otherwise takes it from the
    // setting (in the frame loop), and a headless run keeps the scene's own antialiasing.
    if (options_.liveAntialias.has_value()) {
        rendering::QualitySettings settings = renderer_->qualitySettings();
        settings.antialiasFloor = *options_.liveAntialias ? rendering::kLiveAntialiasFloor : 0.0f;
        renderer_->setQualitySettings(settings);
        log::info("live anti-aliasing: {}", *options_.liveAntialias ? "fxaa" : "off");
    }
    if (!options_.disablePasses.empty()) {
        rendering::SceneRenderer::PassToggles toggles;
        std::string off;
        std::string token;
        std::istringstream stream(options_.disablePasses);
        while (std::getline(stream, token, ',')) {
            if (token.empty()) {
                continue;
            }
            // One table, shared with the panel and with the automatic bisection: a private
            // if-chain here is how an arm ends up reachable from the renderer and not the CLI.
            if (!rendering::SceneRenderer::setPassArm(toggles, token, false)) {
                return fail("--disable: unknown phase '{}' ({})", token,
                            rendering::SceneRenderer::passArmNames());
            }
            off += off.empty() ? token : ", " + token;
        }
        renderer_->setPassToggles(toggles);
        // Printed so the two arms of an A/B can never be confused for each other after the fact.
        log::info("A/B: phases disabled for this run: {}", off);
    }
    // ADR-2200: the Draft view, after the tier and the arms (its ceilings sit on top of whatever they asked for).
    if (!options_.viewMode.empty() || !options_.draftFeatures.empty()) {
        rendering::DraftRequest request;
        request.mode = rendering::viewModeFromName(options_.viewMode).value_or(rendering::ViewMode::Full);
        for (const std::string& f : options_.draftFeatures) {
            const auto eq = f.find('=');
            request.overrides.emplace_back(f.substr(0, eq), *rendering::draftTreatmentFromName(f.substr(eq + 1)));
        }
        if (engine_ != nullptr) { // then the project's editor.draft block (ADR-2203)
            for (const auto& f : engine_->editorDraft().features) {
                request.overrides.push_back(f);
            }
        }
        for (const std::string& why : renderer_->setDraft(request)) {
            log::warn("--draft-feature {}", why);
        }
        viewReason_ = request.mode == rendering::ViewMode::Draft ? api::ViewReason::Requested : api::ViewReason::None;
        log::info("view: {}", rendering::viewModeName(request.mode));
    }
    if (!options_.debugTarget.empty()) {
        static constexpr rendering::AuxDebugView kViews[] = {
            rendering::AuxDebugView::None,      rendering::AuxDebugView::Normal,
            rendering::AuxDebugView::Roughness, rendering::AuxDebugView::Velocity,
            rendering::AuxDebugView::Emission,  rendering::AuxDebugView::Ids,
            rendering::AuxDebugView::Occlusion, rendering::AuxDebugView::Depth,
            rendering::AuxDebugView::LinearDepth, rendering::AuxDebugView::DepthEdges,
            rendering::AuxDebugView::ObjectDepth, rendering::AuxDebugView::Overdraw,
            rendering::AuxDebugView::FragmentDensity,
            rendering::AuxDebugView::TemporalHistory};
        bool found = false;
        for (const auto view : kViews) {
            if (options_.debugTarget == rendering::auxDebugViewName(view)) {
                renderer_->setAuxDebugView(view);
                found = true;
            }
        }
        if (!found) {
            return fail("unknown debug target '{}'", options_.debugTarget);
        }
    }
    return {};
}

// ADR-2165: the renderer options of a run that draws no frames of its own are still checked, so a misspelt
// --tier, --quality-arm, --disable or --debug-target fails the same way whether or not the run renders.
Result<void> Application::validateRendererOptions() const {
    if (!options_.qualityTier.empty()) {
        rendering::QualityTier tier = rendering::QualityTier::Realtime;
        if (!rendering::qualityTierFromName(options_.qualityTier, tier)) {
            return fail("unknown quality tier '{}' (preview|realtime|high|offline)", options_.qualityTier);
        }
    }
    std::string token;
    {
        rendering::QualitySettings settings{};
        std::istringstream stream(options_.qualityArms);
        while (std::getline(stream, token, ',')) {
            if (!token.empty() && !rendering::SceneRenderer::setQualityArm(settings, token)) {
                return fail("unknown quality arm '{}' (one of: {})", token, rendering::SceneRenderer::qualityArmNames());
            }
        }
    }
    {
        rendering::SceneRenderer::PassToggles toggles;
        std::istringstream stream(options_.disablePasses);
        while (std::getline(stream, token, ',')) {
            if (!token.empty() && !rendering::SceneRenderer::setPassArm(toggles, token, false)) {
                return fail("--disable: unknown phase '{}' ({})", token, rendering::SceneRenderer::passArmNames());
            }
        }
    }
    if (!options_.debugTarget.empty()) {
        static constexpr rendering::AuxDebugView kViews[] = {
            rendering::AuxDebugView::None,      rendering::AuxDebugView::Normal,
            rendering::AuxDebugView::Roughness, rendering::AuxDebugView::Velocity,
            rendering::AuxDebugView::Emission,  rendering::AuxDebugView::Ids,
            rendering::AuxDebugView::Occlusion, rendering::AuxDebugView::Depth,
            rendering::AuxDebugView::LinearDepth, rendering::AuxDebugView::DepthEdges,
            rendering::AuxDebugView::ObjectDepth, rendering::AuxDebugView::Overdraw,
            rendering::AuxDebugView::FragmentDensity,
            rendering::AuxDebugView::TemporalHistory};
        bool found = false;
        for (const auto view : kViews) {
            found = found || options_.debugTarget == rendering::auxDebugViewName(view);
        }
        if (!found) {
            return fail("unknown debug target '{}'", options_.debugTarget);
        }
    }
    return {};
}

Result<void> Application::init(const AppOptions& options, const std::filesystem::path& executablePath) {
    initStart_ = std::chrono::steady_clock::now(); // ADR-1090: the profile's load time starts here
    executablePath_ = executablePath;              // ADR-1110: the Quality Lab is found beside this build
    if (const std::filesystem::path prefs = platform::preferencesDirectory(); !prefs.empty()) { // ADR-3500
        arrival::setRecordFile(prefs / "from-elsewhere.json");
        if (!options.headless) {
            arrival::startCounting();
        }
    }
    if (!options.headless) {
        recent_ = RecentFiles(platform::preferencesDirectory() / "recent.json", RecentFiles::kOnHome);
        if (auto r = recent_.load(); !r) {
            log::warn("recent files: {}", r.error().message);
        }
    }
    options_ = options;
    engine_ = std::make_unique<Engine>(options.headless ? EngineMode::Offline : EngineMode::Live);
    // ADR-3204: the providers audio.analyze_song asks (Beat This!, Apple's analysis). Building them starts nothing.
    engine_->setSongProviders(makeSongProviders());
    // ADR-2154: the parked clock is a named setting. A headless run's Offline engine keeps its fixed-step
    // clock (`Offline`), whatever the flag says: its outputs must not change.
    if (!options.headless) {
        if (auto r = engine_->setTimePolicy(options.parkedClock); !r) {
            log::warn("--parked-clock: {}", r.error().message);
        }
    }
    // The edit history bumps this engine's project revisions (ADR-2154).
    edits_.attach(engine_.get());
    // ADR-2165: Studio's host, over this engine: the GPU device and shader library (made below when this run draws
    // frames itself, or lazily by the first render job), the render jobs, and the show's GPU lock (ADR-2167).
    {
        api::EngineHostOptions hostOptions;
        GpuBackendOptions gpuOptions;
        gpuOptions.executable = executablePath;
        gpuOptions.pipelineCache = true;
        gpuOptions.label = gpu::ContextDesc{}.label; // the device Studio has always made ("avgen")
        gpuOptions.surfaceLayer = [this]() -> void* { return window_ ? window_->metalLayer() : nullptr; };
        // The Render workspace's frame view: an API render's RenderJob, for serviceRenderPreview.
        gpuOptions.onRenderStarted = [this](const std::string&, std::shared_ptr<RenderJob> started) {
            apiJob_ = std::move(started);
        };
        gpuOptions.yieldingJobs = !options.headless;
        hostOptions.renderBackend = gpuRenderBackendFactory(std::move(gpuOptions));
        // A render job used to step four frames or 10 ms per UI frame (`job_->step(4, 0.010)`); a headless one ran
        // a frame at a time. The slice is the host's; the frame cap is the job's (submitRenderJob).
        hostOptions.sliceMs = 10.0;
        hostOptions.gpuLockPollSeconds = 0.25;
        // The window's own pipeline wait hook keeps it alive while a job compiles; the assistant waits for the frame.
        hostOptions.pumpWhileCompiling = false;
        // A render nobody at the editor started (an agent's capture, Create's review set) shares the frame loop: its
        // snapshot loads on a worker, and its GPU work is submitted a stage and a frame at a time and polled, never
        // waited on (ADR-364's second amendment). A headless run has no frames to keep.
        hostOptions.prepareOnWorker = !options.headless;
        host_ = std::make_unique<api::EngineHost>(*engine_, std::move(hostOptions));
    }
    // ADR-2133: live control is off in every engine until this turns it on. Before the project loads, so the project's
    // control map opens what it names in a session that may listen, and nothing in one that may not.
    {
        const LiveControl live = liveControlFor(LiveControlAsk{
            .interactive = !options.headless && !options.captureUi && options.uiScript.empty() && options.uiAb.empty(),
            .oscFlag = options.oscPort.has_value() || options.oscBind.has_value(),
            .midiFlag = options.midi.has_value(),
            .noOsc = options.noOsc,
            .e2e = !options.e2eFilter.empty()});
        liveControlAllowed_ = live.osc || live.midi;
        if (options.oscBind) {
            if (auto r = engine_->control().setOscBind(*options.oscBind); !r) {
                return std::unexpected(r.error());
            }
        }
        // OSC waits for the command line's port when there is one (below, after the load), so a run started with
        // --osc-port never takes the project's port -- 9000, usually the editor's -- for the moment in between.
        engine_->control().setLiveOsc(live.osc && !options.oscPort);
        engine_->control().setSystemMidi(live.systemMidi);
        engine_->control().setLiveMidi(live.midi);
        liveOscAfterLoad_ = live.osc;
    }
    if (options.headless) {
        // A headless run gets a control plane too, so `--ai-script` and `--ai-prompt` work without
        // a window. It *reads* the settings file -- an operator who signed in to a Claude account in
        // the app expects a batch run to use it -- and never writes one, because a render has no
        // business changing the user's configuration.
        settingsPath_ = AppSettings::pathIn(platform::preferencesDirectory());
        jobs_ = std::make_unique<JobSystem>(2);
        // Today's headless roots: none. The open project's folder is the one place it reads and writes
        // (`--ai-script` saving the project it was given), and every other path tool says how to give it more.
        initControlPlane(ai::studioSessionOptions());
        if (ai_ != nullptr) {
            ai_->setAppContentFolders(appContentFolders(executablePath)); // the app's own content: closed to every role
        }
        // No theme here. `imgui_` is only constructed alongside the window, further down, so in a
        // headless run this called a method on a null unique_ptr and took down every `--headless`
        // render, the `--render` batch path and `tools/review_frames.py` with it. There is also
        // nothing to theme: a run with no window draws no UI.
        settingsPath_.clear(); // read-only from here: saveSettings() is now a no-op
    }

    if (!options.headless) {
        platform::WindowDesc wdesc;
        wdesc.title = "avgen " + api::version().engine;
        wdesc.width = options.width;
        wdesc.height = options.height;
        // ADR-2293: Studio's minimum window (the kit's metrics), so the region plan always has room for the canvas.
        wdesc.minWidth = static_cast<std::uint32_t>(ui::kit::metrics().minWindowWidth);
        wdesc.minHeight = static_cast<std::uint32_t>(ui::kit::metrics().minWindowHeight);
        // The world is the canvas, and a canvas the size of a dialogue box is not one. An explicit
        // --size still wins: that flag exists so a run can be reproduced at a stated size.
        wdesc.maximised = !options.sizeGiven;
        wdesc.concealed = startSplash_ != nullptr;
        // ADR-2363: a run that states a size (a measurement, a capture) opens on the main display, so a window
        // restored on another screen cannot change the scale it measures at.
        if (options.sizeGiven || options.canvasSize) {
            for (const platform::DisplayInfo& d : platform::Window::displays()) {
                if (d.primary) {
                    wdesc.displayIndex = d.index;
                }
            }
        }
        auto window = platform::Window::create(wdesc);
        if (!window) {
            return std::unexpected(window.error());
        }
        window_ = std::move(*window);
        platform::watchSystemQuit(); // ADR-3455
    }

    // ADR-2165: the GPU device and shader library are the host's. A run that draws frames itself -- the editor, the
    // headless frame loop and its --capture, the headless live profile -- has them made now, exactly as
    // `Application::init` always made them (the window's layer, Dawn's pipeline cache, AVGEN_PIPELINE_CACHE), and
    // builds its live renderer from them. A run that does not -- --render, --queue, --frames 0 (an --ai-script or
    // --save-project with no frames) -- creates no device here: a render job creates it, under the machine's GPU lock,
    // when the first one starts, and a CPU-only run never does. (--pathtrace never reaches the Application: it runs
    // from main, ADR-2244.)
    const bool drawsFrames = !options.headless || options.liveProfile.enabled ||
                             (!options.queue && !options.render && options.frames != 0);
    if (!drawsFrames) {
        log::info("headless: this run draws no frames of its own; no GPU device until a render job needs one");
        if (auto r = validateRendererOptions(); !r) {
            return r;
        }
    }
    if (drawsFrames) {
        if (auto r = initLiveRenderer(); !r) {
            return r;
        }
        if (startSplash_ != nullptr) {
            startSplash_->reached(0.94);
        }
    }

    if (auto applied = applyDebugDraw(); !applied) {
        return applied;
    }

    if (window_) {
        context_->configureSurface(window_->pixelWidth(), window_->pixelHeight());
        if (auto r = renderer_->resize(window_->pixelWidth(), window_->pixelHeight()); !r) {
            return std::unexpected(r.error());
        }
        // ImGui keeps the dock tree and the window geometry in its own ini beside the recent-files
        // list; which panels are open is avgen's and lives next to it (ADR-076). The layer itself was made before the
        // renderer (ADR-1562); from here on a pipeline wait only keeps the window responsive.
        const std::filesystem::path prefs = platform::preferencesDirectory();
        gpu::setPipelineWaitHook([this](const gpu::PipelineCompileProgress& p) {
            platform::Window::pumpSystemEvents();
            if (startSplash_ != nullptr) {
                startSplash_->pipelines(p.started, p.landed);
            }
        });
        context_->setPieceHook([] { platform::Window::pumpSystemEvents(); }); // ADR-3274: a render's frame, piece by piece
        if (bootQuitRequested_) {
            return fail("quit while AV Gen was loading");
        }
        jobs_ = std::make_unique<JobSystem>(2);
        worldBuilder_ = std::make_unique<WorldBuilder>(*jobs_);

        // ---- the AI control plane (ADR-094) ----
        // Built unconditionally, configured only if the user has done so. With nothing configured
        // this costs one object holding a tool table and does nothing at all per frame beyond an
        // empty queue check -- ADR-065's rule that an optional subsystem must not degrade normal
        // operation when idle.
        settingsPath_ = AppSettings::pathIn(prefs);
        {
            api::SessionOptions session = ai::studioSessionOptions();
            session.policy = api::HostPolicy::Live;
            // What an assistant may read: the open project's own folder (the session's rule) and the folders the person
            // lists in Settings > Folders and files, asked for at each call (ADR-3192). No folder is given to it here: not Downloads,
            // not the Desktop, nor the app's own examples and its source tree's assets/ (ADR-3449). The engine still loads
            // whatever an open scene references.
            autosaveAppContent_ = appContentFolders(executablePath);
            const std::vector<std::filesystem::path> appContent = autosaveAppContent_;
            // ADR-2660: no projects folder for the assistant either. It works in the open project (the
            // openProjectFolder rule); a project is made by the person, in the folder they choose. A bare-name
            // project.create from it is refused with what to pass instead (api::noRootsRefusal), never written into a
            // folder nobody chose (it used to be <preferences>/projects).
            initControlPlane(std::move(session));
            if (ai_ != nullptr) {
                ai_->setAppContentFolders(appContent); // closed to Claude Code's Read, Glob and Grep too
            }
            // The person's own session: the app's examples and assets, and the two places a person keeps the file they are
            // about to point at. What they pick themselves, from anywhere, is added as they pick it.
            std::vector<std::filesystem::path> operatorRoots = appContent;
            if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
                for (const char* folder : {"Desktop", "Downloads"}) {
                    std::error_code ec;
                    const std::filesystem::path candidate = std::filesystem::absolute(std::filesystem::path(home) / folder, ec).lexically_normal();
                    if (!ec && std::filesystem::is_directory(candidate, ec)) {
                        operatorRoots.push_back(candidate);
                    }
                }
            }
            initOperatorSession(operatorRoots);
        }
        // Owner decision 3: while a show runs, a client other than the editor's own assistant is refused
        // structural edits, jobs, project calls and seeks. ADR-2176: the show is an output or projection window,
        // a Syphon/NDI share, or performance mode (api/show_state.hpp) -- not the transport playing, not live
        // input -- and while it runs no
        // GPU job starts -- the assistant's included -- and the host holds the machine GPU lock (updateShow, in
        // the frame loop).
        host_->local().setShowState([this] { return currentShowState(); });
        host_->local().setWatchingTake([this] { return watching_ != nullptr; });
        host_->local().setViewHost(&viewHost_); // ADR-2204
        // G-9 D6: camera.direct and its siblings act on the director state the Camera menu acts on.
        host_->local().setDirectorSeam(ai::DirectorSeam{
            &cameraDirection_,
            [this] {
                return panel_ != nullptr && panel_->worldBuilder.lastWorld ? panel_->worldBuilder.lastWorld->composed.plan.heroes
                                                                           : std::vector<world::HeroPoint>{};
            },
            [this] {
                if (renderer_ != nullptr) {
                    renderer_->resetTemporalHistory();
                }
            }});
        // Performance is renderer state, and `src/ai/` lives in avgen_core which cannot see the
        // renderer. So the application -- which owns both -- fills in a plain snapshot, and a
        // session without a renderer simply installs nothing and the tool says so honestly.
        ai_->setPerformanceSource([this] {
            ai::PerformanceSnapshot snapshot;
            if (renderer_ == nullptr) {
                return snapshot;
            }
            const rendering::RenderStats& stats = renderer_->stats();
            snapshot.available = true;
            snapshot.cpuFrameMs = lastCpuFrameMs_;
            snapshot.frameIntervalMs = lastFrameIntervalMs_;
            snapshot.fps = lastFps_;
            snapshot.gpuFrameMs = lastGpuFrameMs_;
            snapshot.pictures = pictures_;
            snapshot.drawCalls = stats.drawCalls;
            snapshot.triangles = stats.triangles;
            snapshot.width = stats.width;
            snapshot.height = stats.height;
            snapshot.visibleInstances = stats.visibleInstances;
            snapshot.culledInstances = stats.culledInstances;
            snapshot.lights = stats.lights;
            snapshot.entities = stats.entities;
            snapshot.shadowDraws = stats.shadowDraws;
            snapshot.particleSystems = stats.particles.systems;
            snapshot.proceduralObjects = stats.procedural.objects;
            for (const gpu::TimelineInterval& pass : renderer_->timeline().passes()) {
                snapshot.gpuPasses.push_back(ai::PassTime{pass.label, pass.ms});
            }
            std::sort(snapshot.gpuPasses.begin(), snapshot.gpuPasses.end(),
                      [](const ai::PassTime& a, const ai::PassTime& b) {
                          return a.milliseconds > b.milliseconds;
                      });
            return snapshot;
        });

        if (store_ == nullptr) {
            store_ = std::make_unique<ui::studio::StudioStore>(); // ADR-2364: the panels' selection lives in it
        }
        panel_ = std::make_unique<ui::ControlPanel>(*store_);
        panel_->world.debug = cliDebug_; // `--debug-draw` seeds the panel; the panel then owns them
        // ...for one project. ADR-1390: the next project opens with this set again, not whatever the last one had on.
        projectSwitch_ = ProjectSwitch(cliDebug_);
        // The world editor records into the application's history rather than one of its own, and
        // registers as the context that answers Copy, Delete and the rest for world objects.
        panel_->editor.attachEdits(edits_);
        if (operatorClient_ != nullptr) { // ADR-2423: the gizmo writes through the person's Session; a headless run has none
            gizmoSession_ = std::make_unique<ui::edit::GizmoSession>(*operatorClient_, store_->availability);
            panel_->editor.attachGizmoSession(*gizmoSession_);
        }
        panel_->edits = &edits_;
        edits_.addContext(panel_->editor);
        panel_->pinnedCanvas = options_.canvasSize; // ADR-2363
        panel_->canvasRenderScale =
            options_.canvasScale != 1.0f ? options_.canvasScale : settings_.canvasRenderScale;
        // §15-§17. Configured here, inside the `panel_ != nullptr` branch, which is the live
        // editor and nothing else: `runHeadless` never reaches this and so never constructs a
        // controller, and a render job sizes its own targets from `RenderSettings` at the Offline
        // tier, whose `renderScale` is pinned to 1 and tested to be.
        {
            const InteractiveResolutionSettings rs = liveQualitySettings();
            autoResolution_.configure(rs);
            startLiveQualityForProject(); // ADR-3062: the project open at start-up starts at its safe rung too
            // ADR-1081: the live editor's readers of the per-object diagnostic records (the selected
            // entity's panel and its trail) name the entity, which builds them; nothing else in a
            // live frame reads them, so the frame does not pay for them.
            renderer_->setDiagnosticRecords(false);
            const auto pinned = livePinnedQuality();
            log::info("live quality: {} (target {:.0f} fps, GPU budget {:.2f} ms, lowest scale {:.2f}x, {})",
                      pinned ? fmt::format("pinned at {}", liveQualityLevelName(*pinned)) : std::string("automatic"),
                      rs.targetFps, rs.budgetMs, static_cast<double>(rs.scaleFloor),
                      liveQualityStrategyLabel(rs.strategy));
        }
        panel_->preview = settings_.preview;
        renderPreview_.enabled = settings_.renderFramePreview || options_.renderPreview; // ADR-320
        panel_->editor.cleanView = settings_.viewportCleanView;
        // The flag outranks the remembered state, and only when it was given: a benchmark arm has
        // to be able to say which mode it is measuring without depending on how this machine's
        // settings file happens to be left.
        if (options_.previewMode) {
            panel_->preview.mode = *options_.previewMode;
        }
        if (options_.liveProfile.enabled && options_.liveProfile.mode == LiveProfileMode::Live &&
            !options_.liveProfile.projection) {
            panel_->preview.quality = ui::PreviewQuality::Native; // ADR-1490: the output size, not the canvas's
        }
        // Never restored: a fullscreen preview closes every panel, and a session that ended in one
        // must not reopen with an empty editor and no record of what was open. The pan is dropped
        // for the same class of reason -- it only means anything against the canvas it was made at.
        panel_->preview.fullscreen = false;
        panel_->preview.panX = 0.0f;
        panel_->preview.panY = 0.0f;
        panel_->director.plane = ai_.get();
        ai_->setRecordingHook(makeRecordingHook()); // ADR-765: the assistant may ask; the person approves
        ai_->setWatchHook(makeWatchHook());         // ADR-767: what the film does on its own
        // ADR-931: the quality evaluator in the Director's loop. Installed whether or not a Critic is
        // configured, so `director.evaluate` answers "no evaluator is configured: --critic ..." rather
        // than claiming the whole capability is absent.
        ai_->setEvaluationHook(makeEvaluationHook(evaluatorOptionsFrom(options_.critic, options_.criticUrl)));
        panel_->director.edits = &edits_;
        panel_->director.onRequestStills = [this](const std::string& task, const directing::Compilation& c) {
            pendingStills_.emplace(task, c); // rendered between frames, never inside the UI pass
            panel_->director.stills.note = "rendering stills...";
            panel_->director.stills.task = task;
        };
        panel_->settings.settings = &settings_;
        panel_->sequence.studioDensity = &settings_.timelineDensity; // ADR-3010
        // ADR-2298: the Claude accounts. Each account is a Claude Code folder under the preferences directory
        // (AVGEN_PREFS_DIR overrides it); no preferences folder, no accounts.
        if (!prefs.empty()) {
            std::vector<std::string> environment;
            for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
                environment.emplace_back(*e);
            }
            const char* home = std::getenv("HOME");
            claudeAccounts_ = std::make_unique<claude::ClaudeAccounts>(
                prefs, settings_.claude, std::move(environment), home != nullptr ? std::filesystem::path(home)
                                                                                 : std::filesystem::path{});
            claudeAccounts_->refresh();
            const char* searchPath = std::getenv("PATH");
            gemini_ = std::make_unique<gemini::GeminiAccount>(prefs / "gemini", settings_.gemini, searchPath != nullptr ? searchPath : "",
                                                              home != nullptr ? std::filesystem::path(home) : std::filesystem::path{});
            gemini_->inUse = [this] { return ai_ != nullptr && ai_->assistant() == ai::AssistantKind::Gemini; };
            gemini_->openInTerminal = [](const std::filesystem::path& file) {
                claude::Launch open;
                open.executable = "/usr/bin/open";
                open.argv = {"open", "-a", "Terminal", file.string()};
                for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
                    open.env.emplace_back(*e);
                }
                auto child = claude::Child::start(open);
                for (int i = 0; child && !child->poll(); ++i) { // `open` hands it over and ends
                    if (i == 300) {
                        return false;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                return child && child->exitCode() == 0;
            };
        }
        panel_->settings.claude = claudeAccounts_.get();
        panel_->settings.gemini = gemini_.get();
        panel_->settings.assistantInUse = [this] { return chosenAssistant(); };
        panel_->settings.assistantBusy = [this] {
            const auto task = ai_ != nullptr ? ai_->currentTask() : nullptr;
            return task != nullptr && !task->finished();
        };
        panel_->settings.chooseAssistant = [this](ai::AssistantKind kind) { return chooseAssistant(kind); };
        panel_->settings.openUrl = [](const std::string& url) { (void)SDL_OpenURL(url.c_str()); };
        panel_->settings.onAppearanceChanged = [this](app::AppearanceTheme theme) {
            if (imgui_) {
                imgui_->applyTheme(theme);
            }
        };
        panel_->settings.canvasRenderScale = &panel_->canvasRenderScale;
        panel_->settings.settingsFile = settingsPath_.generic_string();
        panel_->settings.version = api::version().engine;
        panel_->settings.showInFinder = [](const std::string& file) { revealFile(file); };
        panel_->settings.liveNow = [this] {
            const auto& q = panel_->liveQuality;
            return q.available ? fmt::format("{}, {:.0f} fps", q.level, q.targetFps) : std::string{};
        };
        panel_->settings.onChanged = [this] { saveSettings(); };
        panel_->settings.artAppNotes = [this] {
            std::vector<ui::SettingsPanel::ArtAppNote> out;
            if (ai_ == nullptr) {
                return out;
            }
            for (const ai::AppStatus& a : ai_->artLaneStatus().apps.apps) {
                out.push_back({a.app, a.title, a.installed, a.available, a.reason});
            }
            return out;
        };
        panel_->settings.materialLibraryCount = [](const std::string& folder) {
            std::error_code ec;
            if (folder.empty() || !std::filesystem::is_directory(folder, ec)) {
                return -1;
            }
            return static_cast<int>(ai::listMaterialLibrary(folder, {".sbsar", ".spsm"}).size());
        };
        // ADR-3085: Settings > Folders and files: the OS folder picker, and the check each launch makes.
        panel_->settings.pickFolder = [this](std::function<void(std::string)> done) {
            const char* h = std::getenv("HOME");
            window_->chooseFolderDialog(std::move(done), h != nullptr ? std::string(h) : std::string{});
        };
        panel_->settings.readableFolderProblem = [prefs](const std::string& entry) {
            const auto env = ai::currentFileAccessEnv(prefs);
            if (ai::absentDefaultReadableFolder(entry, env)) {
                return std::string{}; // a default this machine does not have: no warning row
            }
            auto ok = ai::checkReadableFolder(entry, env);
            return ok ? std::string{} : ok.error().message;
        };
        panel_->setLayoutStore(prefs.empty() ? std::filesystem::path{} : prefs / "editor-layout.json",
                               imgui_->hadSavedLayout());
        panel_->jobs = jobs_.get();
        panel_->sequence.jobs = jobs_.get();
        // ADR-2900: the track groups are edited through the person's Session, like the Edit tabs' writes.
        if (operatorClient_ != nullptr && store_ != nullptr) {
            panel_->sequence.client = operatorClient_.get();
            panel_->sequence.availability = &store_->availability;
        }
        panel_->builder = worldBuilder_.get();
        auto dialog = [this](platform::Window::DialogKind kind) {
            return [this, kind] {
                window_->openFileDialog(kind, [this](std::string path) {
                    if (!path.empty()) {
                        loadAny(path);
                    }
                });
            };
        };
        panel_->onDirectCamera = [this] {
            if (auto r = directCameraFromTrack(); !r) {
                log::warn("direct: {}", r.error().message);
                panel_->setStatus(r.error().message);
            } else {
                renderer_->resetTemporalHistory();
                panel_->setStatus("camera cut to the track -- it re-cuts as you star and unstar");
            }
        };
        // **A section edit is a director input** (ADR-247, ADR-249).
        //
        // Song Mode is cut from the section timeline, and the section timeline is edited in the
        // Sequencer -- a different window from the one that holds the Enable button. So retyping a
        // section, or changing its treatment, changed the film's script and left the film alone
        // until somebody thought to press Enable again. Reported as "I set eight Build sections to
        // Rapid Multi-Shot Coverage and when I change this to anything I still get the same shot",
        // and half of that report was this: nothing had re-cut.
        //
        // The gate is here rather than in the panel because the two facts it needs are here. The
        // other two director modes fold the *audio* and never read a section type, so a re-cut for
        // them would be work with no possible effect on the picture.
        panel_->sequence.onSectionsEdited = [this] {
            if (engine_ == nullptr || cameraDirection_.settings.mode != DirectorMode::Song) {
                return;
            }
            if (!engine_->timeline().isAutomated("camera/position")) {
                return; // the camera is with the viewport; nothing to re-cut
            }
            if (auto r = directCameraFromTrack(); !r) {
                log::warn("direct: {}", r.error().message);
                if (panel_ != nullptr) {
                    panel_->setStatus(r.error().message);
                }
            } else if (renderer_ != nullptr) {
                renderer_->resetTemporalHistory();
            }
        };
        panel_->onClearCameraAutomation = [this] {
            // Parking the camera's automation rather than disabling the whole timeline: a project
            // may automate other things, and handing the camera back is not a reason to stop those.
            // The same call a viewport drag makes, so both mean exactly one thing (ADR-582: park,
            // never destroy).
            static_cast<void>(releaseDirectedCamera(*engine_, cameraDirection_));
            panel_->setStatus(engine_->directorParked()
                                  ? "camera handed back to you. The director's cut is kept: world "
                                    "effects still follow it, and Resume Director puts it back."
                                  : "camera handed back to you");
        };
        // ADR-582: the parked cut back exactly as it was, with no re-bake.
        panel_->onResumeDirector = [this] {
            auto resumed = resumeDirectedCamera(*engine_, cameraDirection_);
            if (!resumed) {
                panel_->setStatus("could not resume the director: " + resumed.error().message);
                return;
            }
            if (renderer_ != nullptr) {
                renderer_->resetTemporalHistory();
            }
            panel_->setStatus("the director has the camera again, with the same cut as before");
        };
        // ADR-582: the one deliberate way to throw a cut away. Only reachable through the panel's
        // confirmation, because unlike every other camera action it cannot be undone by Resume.
        panel_->onDiscardDirectorsCut = [this] {
            const std::size_t removed = discardDirectorsCut(*engine_, cameraDirection_);
            panel_->setStatus("the director's cut was discarded (" + std::to_string(removed) +
                              " item(s)); Enable Auto-director makes a new one");
        };
        // One action, three routes (ADR-216): the File menu item, the O shortcut and the Sequencer's
        // Import Audio... button. The menu item and the shortcut are *not* duplicates of each other
        // -- one is discoverable and one is fast -- and the button is where a person looking at a
        // timeline goes to put a song on it. All three are this callback.
        panel_->onFreeCamera = [this]() { ensureFreeCamera(/*deliberate=*/true); };
        // ADR-391. Choosing what the canvas shows is the host's state, because the host is what
        // knows the two things that overrule the choice (see `effectiveViewportView`).
        panel_->onViewportView = [this](scene::ViewportView view) {
            viewportView_ = view;
            applyViewportView();
        };
        panel_->onOpenAudio = dialog(platform::Window::DialogKind::Audio);
        panel_->sequence.onOpenAudio = panel_->onOpenAudio;
        panel_->onOpenScene = dialog(platform::Window::DialogKind::Scene);
        panel_->onOpenEnvironment = dialog(platform::Window::DialogKind::Environment);
        panel_->onOrbScene = [this] { engine_->loadOrbScene(); };
        panel_->onOpenShader = dialog(platform::Window::DialogKind::Shader);
        panel_->composition.choosePicture = [this](std::function<void(std::string)> chosen) { // ADR-3410
            window_->openFileDialog(platform::Window::DialogKind::Picture, std::move(chosen));
        };
        panel_->onOpenPostShader = [this] {
            window_->openFileDialog(platform::Window::DialogKind::Shader, [this](std::string path) {
                if (path.empty()) {
                    return;
                }
                if (auto id = engine_->addShaderLayer(path, shaders::LayerStage::Post); !id) {
                    log::error("shader: {}", id.error().message);
                    panel_->setStatus(id.error().message);
                }
            });
        };
        panel_->shaderErrorFor = [this](std::uint32_t id) { return renderer_->shaderStack().errorFor(id); };
        panel_->onSaveScene = [this] {
            window_->saveFileDialog(platform::Window::SaveKind::Scene, [this](std::string path) {
                if (path.empty()) return;
                if (auto r = engine_->saveComposition(path); !r) {
                    panel_->setStatus(r.error().message);
                } else {
                    panel_->setStatus("scene saved " + std::filesystem::path(path).filename().string());
                }
            });
        };
        auto addAssetNode = [this](scene::NodeKind kind, platform::Window::DialogKind dialogKind) {
            return [this, kind, dialogKind] {
                window_->openFileDialog(dialogKind, [this, kind](std::string path) {
                    if (path.empty()) return;
                    scene::CompositionNode node;
                    node.kind = kind;
                    node.asset = path;
                    node.name = std::filesystem::path(path).stem().string();
                    panel_->addNodeByHand(*engine_, std::move(node));
                });
            };
        };
        panel_->onAddGltfNode = addAssetNode(scene::NodeKind::Gltf, platform::Window::DialogKind::Scene);
        panel_->onAddSceneNode = addAssetNode(scene::NodeKind::Scene, platform::Window::DialogKind::Any);
        // ADR-2272: File > Save Project and Save Project As are the project flows (initProjectExperience).
        // ADR-2270: missing entries stay in the list (Home marks them, with Locate and Remove); the legacy menu, which
        // has neither, shows the present ones.
        panel_->recentProjects = recent_.presentPaths();
        if (auto examples = loadExamples(exampleSearchDirs(executablePath))) {
            bundledExamples_ = std::move(*examples);
        } else {
            log::warn("examples: {}", examples.error().message);
        }
        initStudioShell();
        initProjectExperience();
        // Opening a lab is opening its fixture *and* selecting what to look at while it is open.
        // The second half is why a lab is not just a project to open.
        openLab_ = [this](const labs::LabDescriptor& lab) {
            // The overlay selection is part of opening the lab, so it moves inside the gated
            // action (ADR-440). Left outside, cancelling the prompt would still have switched the
            // overlays and the status line -- a Cancel that changed something is not a Cancel.
            const std::filesystem::path fixture = labs::repositoryRoot() / std::string(lab.fixture);
            const auto overlays = labs::overlaysFor(lab.id);
            const std::string note = fmt::format("{}: {}", lab.title, lab.question);
            //
            // ADR-1390: the overlays are *expected* rather than written into the panel. Written, they outlived the lab:
            // nothing ever wrote them back, so every project opened afterwards drew the lab's axes, light arrows and
            // joints. Expected, they are the overlays the fixture's open applies (`serviceProjectSwitch`), and the next
            // open applies the session's again.
            requestClose(ui::CloseIntent::OpenProject,
                         [this, fixture, overlays, note] {
                             projectSwitch_.expectOverlays(overlays);
                             beginOpen(fixture);
                             panel_->setStatus(note);
                         },
                         fixture);
        };
        // The loader names the stage it is entering. Only the live editor installs this: offline
        // has no window to tell and `runHeadless` must not acquire a dependency on one.
        //
        // Nothing repaints while it fires, because the load owns the main thread -- see `loadAny`.
        // It earns its place for the two things it can still do: the stage the loader reached is on
        // screen the moment the frame resumes, so a load that *failed* says where, and
        // `Engine::lastLoadTimings` gets the per-stage breakdown that turned "opening a project
        // freezes the application" into a number.
        engine_->setLoadReporter([this](const Engine::LoadStage& at) {
            if (panel_ == nullptr) {
                return;
            }
            // Every project load, whoever started it; cleared at the top of the next frame (ADR-2297).
            panel_->loading.reported(at.name, at.index, at.count);
        });
        // Art direction (ADR-041): the shipped looks are the app's own resources.
        {
            auto looks = loadShippedLooks(executablePath);
            if (!looks.empty()) {
                log::info("looks: {} available", looks.size());
                engine_->setLooks(std::move(looks));
            }
        }
        // ---- the project's render settings (the preview toolbar's output size); renders are the Render workspace's ----
        panel_->renderSettings = &engine_->renderSettings();
        panel_->renderer = renderer_.get();
        liftViewportLimits_ = options.liftViewportLimits;
        panel_->outputs = &outputs_;
        panel_->shareStatus = share::TextureShare::describe();
        panel_->onShare = [this](const std::string& kind, const std::string& name) { applyShare(kind, name); };
        panel_->onOutputsChanged = [this] {
            if (auto r = outputs_.open(*context_, *shaders_); !r) {
                panel_->setStatus(r.error().message);
            }
            storeOutputsToProject();
        };
        // ADR-1025: the Live panel. Device choices are this machine's, so they go to the settings file.
        panel_->onLiveAudioInput = [this](const std::string& name) {
            if (name.empty()) {
                engine_->stopAudioInput();
            } else if (auto r = openAudioInput(name); !r) {
                panel_->setStatus("audio input: " + r.error().message);
                return;
            }
            if (liveShow_ != nullptr) {
                liveShow_->personOpenedInput(!name.empty());
            }
            settings_.live.audioInput = name;
            saveSettings();
        };
        panel_->onLiveInputMain = [this](std::vector<std::uint32_t> channels) {
            engine_->setInputMainChannels(channels);
            if (const audio::AudioInput* input = engine_->audioInput(); input != nullptr) {
                const std::string id = inputDeviceId(input->deviceId().empty() ? input->deviceName() : input->deviceId());
                if (!id.starts_with("synthetic:")) {
                    if (channels.empty()) {
                        settings_.live.inputMain.erase(id);
                    } else {
                        settings_.live.inputMain[id] = channels;
                    }
                    saveSettings();
                }
            }
        };
        // ADR-1521: the channel map of the open device, remembered for it by its id.
        panel_->onLiveInputSources = [this](std::vector<audio::InputSource> sources) {
            engine_->setInputSources(std::move(sources));
            if (const audio::AudioInput* input = engine_->audioInput(); input != nullptr) {
                const std::string id = inputDeviceId(input->deviceId().empty() ? input->deviceName() : input->deviceId());
                if (!id.starts_with("synthetic:")) {
                    settings_.live.inputSources[id] = engine_->inputSources();
                    saveSettings();
                }
            }
        };
        ui::keepMidiInput(*panel_, settings_, [this] { // ADR-3419
            saveSettings();
            liveShow().personChoseMidiDevice(settings_.live.midiInput != "*"); // ADR-3444
        });
        // ADR-1704: MIDI devices switched off in the MIDI panel are this machine's choice, kept with its other settings.
        engine_->control().setDisabledDevices(settings_.live.midiDisabled);
        ui::keepClockDevice(*engine_, panel_->midi, settings_, [this] { saveSettings(); }); // ADR-3359
        // ADR-1705: the MIDI rig, this performer's mappings for every scene, beside the settings and never in a project.
        midiRigPath_ = control::MidiRig::pathIn(prefs);
        if (auto rig = control::MidiRig::load(midiRigPath_); !rig) {
            // Unreadable as a whole: left on disk untouched (nothing saves over it this session) and said.
            log::warn("midi rig: {}", rig.error().message);
            midiRigPath_.clear();
        } else {
            for (const std::string& w : rig->warnings) {
                log::warn("{}", w);
            }
            engine_->control().setRig(std::move(rig->mappings));
        }
        midiRigSaved_ = engine_->control().rigRevision();
        panel_->midi.onDisabledDevicesChanged = [this](const std::vector<std::string>& ids) {
            settings_.live.midiDisabled = ids;
            saveSettings();
        };
        // ADR-2425: the scenes a performer steps through are the set list: their own projects, in their order.
        setList_ = SetList::fromPaths(settings_.live.setList);
        setListChanged();
        panel_->onStartProjection = [this] { startProjection(); };
        panel_->onStopProjection = [this] { stopProjection(); };
        panel_->onLiveQualityChanged = [this] { saveSettings(); }; // ADR-1087: serviceLiveQuality applies it
        wireLivePerformancePanel(); // ADR-1100/1101
        panel_->onProjectionSettingsChanged = [this] {
            saveSettings();
            // A running projection follows the new choice: the window is reopened with it.
            if (projection_.state() == Projection::State::Running && outputs_.find(kProjectionOutputName) != nullptr) {
                outputs_.remove(kProjectionOutputName);
                openProjectionWindow();
            }
        };
        panel_->onLiveSmoothing = [this](float smoothing) {
            settings_.live.smoothing = std::clamp(smoothing, 0.25f, 4.0f);
            engine_->setLiveSonicSmoothing(settings_.live.smoothing);
            saveSettings();
        };
    }

    if (options.example) {
        auto examples = loadExamples(exampleSearchDirs(executablePath));
        bool found = false;
        if (examples) {
            for (const auto& ex : *examples) {
                if (ex.name == *options.example) {
                    if (auto r = openAny(ex.file); !r) {
                        log::error("example '{}': {}", ex.name, r.error().message);
                        if (options.headless) return std::unexpected(r.error());
                    }
                    found = true;
                }
            }
        }
        if (!found) {
            log::error("example '{}' not found", *options.example);
            if (options.headless) return fail("example '{}' not found", *options.example);
        }
    }
    // The project restores its own audio/scene/environment; explicit flags below override it.
    if (options.project) {
        if (auto r = engine_->loadProject(*options.project); !r) {
            log::error("project: {}", r.error().message);
            if (options.headless) {
                return std::unexpected(r.error());
            }
            if (panel_) panel_->setStatus(r.error().message);
        } else if (auto scene = engine_->requireProjectScene(); !scene && (options.headless || options.render)) {
            // ADR-1288: headless and render runs refuse a project whose scene did not load
            log::error("project: {}", scene.error().message);
            return std::unexpected(scene.error());
        } else if (!options.headless) {
            rememberProject(*options.project);
        }
    }
    if (options.generateRecipe) {
        if (auto r = generateWorldFromRecipe(*options.generateRecipe); !r) {
            log::error("generate: {}", r.error().message);
            if (options.headless) {
                return std::unexpected(r.error());
            }
            if (panel_) panel_->setStatus(r.error().message);
        }
    }
    if (options.dropPinnedOverrides && options.project) {
        // ADR-2132: the explicit cleanup of a project an older save inflated. Changes nothing on disk by itself; the
        // `--save-project` that goes with it writes the result.
        const std::size_t dropped = engine_->dropPinnedOverrides();
        log::info("project: {} parameter value(s) that only repeated the scene's own value will not be written",
                  dropped);
        if (!options.saveProject) {
            log::warn("--drop-pinned-overrides without --save-project changes nothing on disk");
        }
    }
    if (options.midi) {
        engine_->control().setStrictMidiFilter(*options.midi); // ADR-3419: --midi is taken as it is
    }
    if (options.oscPort || options.oscBind || options.midi) {
        // ADR-2133: the command line's live-control requests, over whatever the project's control map said.
        auto map = engine_->control().map();
        if (options.oscPort) {
            map.oscPort = static_cast<std::uint16_t>(std::clamp(*options.oscPort, 0, 65535));
        }
        if (options.oscPort || options.oscBind) {
            map.oscEnabled = !options.noOsc;
        }
        if (options.midi) {
            map.midiEnabled = true;
            map.midiFilter = *options.midi;
        }
        engine_->control().setMap(std::move(map));
    }
    engine_->control().setLiveOsc(liveOscAfterLoad_); // ADR-2133: now on the port the command line asked for
    if (options.input && !options.headless) {
        if (auto r = openAudioInput(*options.input); !r) {
            log::error("audio input: {}", r.error().message);
            if (panel_) panel_->setStatus(r.error().message);
        }
    }
    // ADR-1025.
    if (options.live && !options.headless) {
        engine_->setLiveForced(true);
        if (auto r = engine_->setLiveSonic(true); !r) {
            log::error("live sonic: {}", r.error().message);
        }
    }
    if (options.sonicLiveLog && !options.headless) {
        liveLog_ = std::make_unique<std::ofstream>(*options.sonicLiveLog);
        engine_->setKeepFrameEvents(true); // ADR-1605: events are logged on the frame they fired
        if (!*liveLog_) {
            log::error("--sonic-live-log: cannot write '{}'", *options.sonicLiveLog);
            liveLog_.reset();
        }
    }
    if (options.scene) {
        if (auto r = engine_->loadScene(*options.scene); !r) {
            log::error("scene: {}", r.error().message);
            if (options.headless) {
                return std::unexpected(r.error());
            }
            if (panel_) panel_->setStatus(r.error().message);
        }
    }
    if (options.composition) {
        if (auto r = engine_->loadComposition(*options.composition); !r) {
            log::error("composition: {}", r.error().message);
            if (options.headless) {
                return std::unexpected(r.error());
            }
            if (panel_) panel_->setStatus(r.error().message);
        }
    }
    if (options.environment) {
        if (auto r = engine_->loadEnvironment(*options.environment); !r) {
            log::error("environment: {}", r.error().message);
            if (options.headless) {
                return std::unexpected(r.error());
            }
            if (panel_) panel_->setStatus(r.error().message);
        }
    }

    if (options.audio) {
        loadAudio(*options.audio);
        if (!engine_->hasAudio() && options.headless) {
            return fail("headless run requires a loadable audio file");
        }
    }
    // ADR-929: a Director Plan from the command line, after the world and the track (a plan names
    // subjects and places musical times) and before the director, so a Song Mode cut sees the set
    // pieces the plan placed.
    if (options.plan) {
        auto applied = applyPlanFile(*engine_, *options.plan);
        if (options.planReport) {
            nlohmann::json doc = applied ? applied->toJson()
                                         : nlohmann::json{{"error", applied.error().message}};
            std::ofstream out(*options.planReport);
            out << doc.dump(2) << '\n';
            if (!out) {
                log::error("--plan-report: cannot write {}", options.planReport->string());
            }
        }
        if (!applied) {
            log::error("--plan: {}", applied.error().message);
            if (options.headless) {
                return std::unexpected(applied.error());
            }
            if (panel_) panel_->setStatus(applied.error().message);
        } else {
            for (const std::string& line : applied->diff) {
                log::info("plan {}: {}", applied->planId, line);
            }
            if (!applied->blocked.empty()) {
                const std::string message =
                    fmt::format("--plan: {} item(s) of plan '{}' could not be built: {}", applied->blocked.size(),
                                applied->planId, fmt::join(applied->blocked, ", "));
                log::error("{}", message);
                if (options.headless) {
                    return fail("{}", message);
                }
                if (panel_) panel_->setStatus(message);
            }
        }
    }
    if (options.directCamera) {
        // After the world *and* the track, because the director needs both: it shoots the world's
        // heroes and it cuts to the music. This used to sit above, between `--generate` and
        // `--scene`, on the reasoning that a generated world has no heroes until it is installed --
        // which is true and insufficient. `--composition` loads thirty lines further down and
        // `--audio` sixty, so `avgen --composition w.scene.json --audio t.wav --direct` reached the
        // director with no scene at all and failed with "--direct needs a scene; load a project or
        // generate a world first" every single time. The flag worked only for `--project` and
        // `--generate`, which is not what its own usage line claims.
        //
        // The project's own Auto-director settings first, and the command line's over the top of
        // them. `syncDirectorSettings()` is what normally carries a loaded project's settings onto
        // this copy, and it runs *below* -- so before this line, `--project p.json --direct` on a
        // project that had saved a shot mode directed with the defaults and silently produced a
        // different film from the one the file describes. The same shape of bug as the missing
        // `settings` argument ADR-225 records, in the other direction.
        //
        // Only here, and deliberately not inside `directCameraFromTrack()`: on the interactive path
        // that function is called by the panel *while a slider is being dragged*, and the engine's
        // copy has not caught up yet -- taking it there would throw the drag away.
        cameraDirection_.settings = engine_->autoDirector();
        lastDirectorSync_ = cameraDirection_.settings;
        if (auto r = directCameraFromTrack(); !r) {
            log::error("direct: {}", r.error().message);
            if (options.headless) {
                return std::unexpected(r.error());
            }
            if (panel_) panel_->setStatus(r.error().message);
        }
    }
    for (const auto& [file, isPost] : options.shaders) {
        auto id = engine_->addShaderLayer(file, isPost ? shaders::LayerStage::Post : shaders::LayerStage::Background);
        if (!id) {
            log::error("shader: {}", id.error().message);
            if (options.headless) {
                return std::unexpected(id.error());
            }
            if (panel_) panel_->setStatus(id.error().message);
        }
    }
    // The two halves of a lab case that are not flags: the second it is about, and the overlays
    // its lab looks at while asking its question (spec 8, 32). Both after the load, because there
    // is nothing to seek in and no panel to configure before it.
    //
    // `seekSeconds` moves the clock and `update` re-derives the scene (ADR-091); this only does the
    // first, and that is correct -- the run loop's next `update` is what derives the frame. A
    // `seekSeconds` here followed by a read here would report the frame the engine was already on,
    // which is the mistake that has produced two false results in this repository.
    // ADR-1390: whatever start-up opened was configured by the code that opened it; from here on a change of project
    // is the frame loop's to notice.
    projectSwitch_.sync(engine_->projectGeneration());
    // ADR-2231: the camera this run looks through, on the session's own engine (the headless loops, the live profile
    // and the editor's viewport; a render job gets it through RenderSettings::camera). An unknown name fails start-up
    // with the list of names, rather than measuring or showing the film under a camera nobody asked for.
    if (!options.camera.film()) {
        if (auto r = engine_->pinCamera(options.camera); !r) {
            return std::unexpected(r.error());
        }
        if (const scene::Composition* comp = engine_->composition()) {
            viewportView_ = comp->viewportView(); // the editor's frame loop re-applies its own view every frame
        }
        log::info("camera: through {}", describeRenderCamera(options.camera));
    }
    if (options.labCase) {
        const labs::LabCase& c = *options.labCase;
        if (c.timeSeconds > 0.0) {
            engine_->seekSeconds(c.timeSeconds);
        }
        if (const auto id = labs::findLab(c.lab); id && panel_) {
            panel_->world.debug = labs::overlaysFor(*id);
            panel_->world.showDebugOptions = true;
        }
        log::info("{} case {}: {}", c.lab, c.number, c.title);
        log::info("  reproduce: {}", labs::reproduceCommand(c));
    }

    // Hot reload of the engine's own shaders.
    for (const char* name : {"common.wgsl", "pbr.wgsl", "grid.wgsl", "skybox.wgsl", "tonemap.wgsl"}) {
        if (shaders_ == nullptr) {
            break; // ADR-2165: a run with no live renderer has no engine shaders to reload
        }
        if (auto located = shaders_->locate(name)) {
            engineShaderWatcher_.watch(*located);
        }
    }
    // Diagnostic (QA pass W1): the live editor opened on a given second, so the interactive frame
    // can be profiled on the shot in question rather than only on whatever the film opens with.
    if (options.startAt && !options.headless) {
        engine_->seekSeconds(*options.startAt);
    }
    playOnLaunch(*engine_, options.autoplay);
    if (!options.headless) {
        // Output windows from the project, then from --output flags (ADR-022).
        applyOutputsFromProject();
        for (const auto& spec : options.outputs) {
            OutputDesc desc;
            desc.name = "output" + std::to_string(outputs_.outputs().size() + 1);
            try {
                desc.display = std::stoi(spec.substr(0, spec.find(':')));
                if (const auto colon = spec.find(':'); colon != std::string::npos) {
                    const std::string opt = spec.substr(colon + 1);
                    if (opt == "fullscreen") {
                        desc.fullscreen = true;
                    } else if (const auto x = opt.find('x'); x != std::string::npos) {
                        desc.width = static_cast<std::uint32_t>(std::max(1, std::stoi(opt.substr(0, x))));
                        desc.height = static_cast<std::uint32_t>(std::max(1, std::stoi(opt.substr(x + 1))));
                    }
                }
            } catch (const std::exception&) {
                log::error("--output expects <display>[:fullscreen|:WxH], got '{}'", spec);
                continue;
            }
            if (auto r = outputs_.add(desc); !r) {
                log::error("output: {}", r.error().message);
            }
        }
        if (auto r = outputs_.open(*context_, *shaders_); !r) {
            log::warn("outputs: {}", r.error().message);
        }
        storeOutputsToProject();        if (options.syphon) {
            applyShare("syphon", *options.syphon);
        } else if (options.ndi) {
            applyShare("ndi", *options.ndi);
        }
    }
    return {};
}

void Application::loadAudio(const std::filesystem::path& path) {
    auto result = engine_->loadAudio(path);
    if (!result) {
        log::error("open audio: {}", result.error().message);
        if (panel_) {
            panel_->setStatus(result.error().message);
        }
        return;
    }
    if (panel_) {
        panel_->setStatus({});
    }
    if (window_) {
        window_->setTitle("avgen " + api::version().engine + " - " + path.filename().string());
    }
}

void Application::applyShare(const std::string& kind, const std::string& name) {
    share_.close();
    if (panel_) {
        panel_->shareOpen = false;
        panel_->shareFailed = false;
    }
    if (kind == "off") {
        if (panel_) panel_->shareStatus = share::TextureShare::describe();
        return;
    }
    const auto k = kind == "ndi" ? share::ShareKind::Ndi : share::ShareKind::Syphon;
    if (auto r = share_.open(k, *context_, name.empty() ? "avgen" : name); !r) {
        log::error("share: {}", r.error().message);
        if (panel_) {
            panel_->setStatus(r.error().message);
            panel_->shareStatus = r.error().message;
            panel_->shareFailed = true;
        }
        return;
    }
    log::info("sharing the frame as {} '{}'", kind, share_.name());
}

// ---- opening something, one frame later (the brief's section 5) -------------------------------
//
// Every interactive open funnels through here: the File menu, Open Recent, the examples list, the
// asset browser and a file dropped on the window. It used to do the work on the spot, which meant
// the main thread disappeared into `Engine::loadProject` for about two seconds with the window
// holding whatever was last painted -- an editor that looks exactly like an editor that ignored
// the click.
//
// The load is *not* moved to a worker, and that is a decision rather than an omission: the
// composition is not thread-safe, the environment map's prefilter is GPU work and all GPU work here
// is the main thread's, and the parameter set is torn down and rebuilt underneath everything that
// reads it. ADR-084 rejected threading a far smaller piece of this for the same reasons, and
// section 19 of the brief rules out moving unsafe work to a background thread to make a number look
// better.
//
// What is safe is to *say so first*. The request is remembered, the canvas paints "Opening <name>"
// over the scene that is still there, that frame is presented, and the load runs at the top of the
// next one. The freeze is the same length; it stops being ambiguous. The part that actually made it
// shorter is `world::scatter` being threaded, which is a third of it.
//
// Before the first frame there is no panel and nothing to paint on, so start-up opens immediately.
ui::workspace::AgentAccess Application::agentAccess() {
    if (projectUi_ == nullptr || store_ == nullptr || !store_->session.projectOpen() || store_->session.project.folder.empty()) {
        return {}; // Home, or work that was never saved
    }
    const ui::studio::AppState state = projectUi_->appState();
    const std::string& folder = store_->session.project.folder;
    if (folder != accessFolder_) {
        accessFolder_ = folder;
        const ai::FileAccessEnv env = ai::currentFileAccessEnv(platform::preferencesDirectory());
        accessFolderClosed_ = ui::workspace::folderClosedToAgents(folder, env);
        accessFolderTooWide_ = ai::tooWideForAgents(folder, ai::sharedFolders(env));
    }
    ui::workspace::ProjectAccessFacts facts;
    facts.gone = state.gone;
    facts.followsWhen = projectUi_->followsWhen();
    facts.closed = accessFolderClosed_;
    facts.tooWide = accessFolderTooWide_;
    facts.readOnly = state.readOnly;
    ui::workspace::AgentAccess access = ui::workspace::agentAccessFor(facts);
    if (!access.blocked.empty() || state.externalCount.value_or(0) == 0) {
        return access;
    }
    // Looked at again only when the list or the readable folders change: both take the disk.
    std::string key = folder + "\n" + std::to_string(*state.externalCount);
    for (const ui::studio::AssetItem& item : state.external) {
        key += "\n" + item.path;
    }
    for (const std::string& entry : settings_.claude.readableFolders) {
        key += "\n" + entry;
    }
    if (key != accessOutsideKey_) {
        accessOutsideKey_ = key;
        std::vector<ui::workspace::OutsideFile> listed;
        for (const ui::studio::AssetItem& item : state.external) {
            listed.push_back({item.path, item.kind == "audio" || item.kind == "audioClip" || item.kind == "stem"});
        }
        std::vector<std::filesystem::path> readable = autosaveAppContent_; // what ships with the app
        if (ai_ != nullptr) {
            const std::vector<std::filesystem::path> folders = ai_->readAccessNow().folders;
            readable.insert(readable.end(), folders.begin(), folders.end());
        }
        accessOutside_ = ui::workspace::withOutsideFiles({}, listed, *state.externalCount, readable);
    }
    access.outside = accessOutside_.outside;
    access.importable = accessOutside_.importable;
    return access;
}

bool Application::attachDropped(const std::string& path) {
    if (create_ == nullptr || store_ == nullptr || store_->workspace.current != ui::shell::WorkspaceId::Create ||
        !create_->canAttach() || ui::studio::importKindOf(path) == ui::studio::ImportKind::Project) {
        return false;
    }
    return create_->attachFiles({path});
}

void Application::takeHandedFiles(const std::vector<std::string>& arrived) {
    handedAtStart_.insert(handedAtStart_.end(), arrived.begin(), arrived.end());
    // Studio refuses to open anything until it knows what is open. With the shaders kept from an earlier run, a double
    // clicked project arrives on the first frame, before that: it waits, as one that arrives while they compile does.
    if (store_ != nullptr && !store_->session.known) {
        return;
    }
    for (const std::string& path : std::exchange(handedAtStart_, {})) {
        takeHanded(path);
    }
}

void Application::takeHanded(const std::string& path) {
    std::error_code ec;
    const bool recipe = world::isRecipeFile(path);
    if (projectUi_ != nullptr && !recipe &&
        (package::isPackage(path) || std::filesystem::is_directory(path, ec) || opensADifferentProject(path))) {
        const std::string refused = watching_ != nullptr ? "A take is playing: stop it first" : "";
        if (projectUi_->openHanded(path, refused) == ui::studio::ProjectController::Handed::AlreadyOpen) {
            window_->bringToFront();
        }
        return;
    }
    if (watching_ != nullptr) {
        return; // the take is what is on screen; nothing is added to the project under it
    }
    // A recipe makes a project of its own, so it is held to the same gate.
    if (recipe && projectUi_ != nullptr && !projectUi_->mayOpen(path)) {
        return;
    }
    if (!attachDropped(path)) {
        loadAny(path);
    }
}

void Application::loadAny(const std::filesystem::path& path) {
    if (panel_ == nullptr) {
        performOpen(path);
        return;
    }
    // ADR-440. A project replaces the one that is open, so it is offered the prompt first; audio,
    // an environment map, a scene and a shader are *added to* the open project and are not a close.
    // The check is on what the open would do, not on which menu asked for it, so Open Recent, the
    // examples list, the labs and a dropped file are all covered by this one line.
    if (opensADifferentProject(path)) {
        const std::filesystem::path copy = path;
        requestClose(ui::CloseIntent::OpenProject, [this, copy] { beginOpen(copy); }, path);
        return;
    }
    beginOpen(path);
}

// ---- ADR-1063: the live scene switcher ------------------------------------------------------------------------

void Application::switchLiveScene(int index) {
    if (engine_ == nullptr || index < 0 || index >= static_cast<int>(setList_.size())) {
        return;
    }
    const std::filesystem::path target = setList_.entries()[static_cast<std::size_t>(index)].file;
    const int current = setList_.indexOf(engine_->projectPath());
    if (current == index) {
        return;
    }
    resumePlayAfterSwitch_.reset();
    // ADR-1342: loading a project parks its transport at 0. A switch made while the picture moves (playing, or
    // projecting) resumes play once the next scene has loaded; any other open stays stopped (ADR-3389).
    if (switchKeepsPlaying(*engine_, projection_.state() == Projection::State::Running)) {
        resumePlayAfterSwitch_ = target;
    }
    if (current >= 0 && panel_ != nullptr) {
        // From one listed project to another: straight in, with the performer's response carried. A performer mid-set is
        // not asked whether to save; anything else goes through the prompt, as every open does (ADR-440).
        carryResponse_ = captureResponse(engine_->params());
        beginOpen(target, false);
        return;
    }
    loadAny(target);
}

// ADR-2425: the one door to a cue. The sources that are the person (the set list's buttons, Page Up and Down, a program
// change, a mapped step) arrive here; an assistant's or another session's would be refused, as the live policy already
// refuses `project.open` to them during a show.
bool Application::cue(const CueRequest& request) {
    if (watching_ != nullptr) {
        return false;
    }
    if (const std::string why = cueRefusal(request.source); !why.empty()) {
        log::warn("set list: cue from {} refused: {}", cueSourceName(request.source), why);
        return false;
    }
    if (request.index < 0 || request.index >= static_cast<int>(setList_.size())) {
        return false;
    }
    const SetListEntry& entry = setList_.entries()[static_cast<std::size_t>(request.index)];
    std::error_code ec;
    if (!std::filesystem::exists(entry.file, ec)) {
        log::warn("set list: {}: {}", entry.name, kMissingText);
        return false;
    }
    switchLiveScene(request.index);
    return true;
}

void Application::setListChanged() {
    settings_.live.setList = setList_.toPaths();
    saveSettings();
}

ui::studio::SetListView Application::setListView() const {
    return ui::studio::buildSetListView(setList_, engine_ != nullptr ? engine_->projectPath() : std::filesystem::path{});
}

void Application::serviceLiveScenes() {
    if (engine_ == nullptr || watching_ != nullptr) {
        return;
    }
    // ADR-1342: the scene a switch asked to keep playing has loaded (its load parked the transport): play it.
    if (resumePlayAfterSwitch_ && !pendingOpen_) {
        const int loaded = setList_.indexOf(engine_->projectPath());
        resumeAfterSwitch(*engine_, resumePlayAfterSwitch_,
                          loaded >= 0 && setList_.indexOf(*resumePlayAfterSwitch_) == loaded);
    }
    // A program change from a device, or a mapped Next / Previous (ADR-1063, ADR-1705): the person's own hardware.
    if (const auto request = controlCue(engine_->control().takeProgramChange(), engine_->control().takeLiveSceneSteps(),
                                        setList_.indexOf(engine_->projectPath()), static_cast<int>(setList_.size()),
                                        engine_->liveInputOn())) {
        (void)cue(*request);
    }
    saveMidiRig(false);
}

// ADR-1705: the rig changed (Learn, an edit, a promote): its own file, never the project's. At most once a second, so a
// slider dragged in the rig mapping's editor does not write the file every frame; the destructor writes what is left.
void Application::saveMidiRig(bool force) {
    if (engine_ == nullptr) {
        return;
    }
    const std::uint64_t revision = engine_->control().rigRevision();
    if (revision == midiRigSaved_) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (!force && now - midiRigSavedAt_ < std::chrono::seconds(1)) {
        return;
    }
    midiRigSaved_ = revision;
    midiRigSavedAt_ = now;
    if (midiRigPath_.empty()) {
        return;
    }
    control::MidiRig rig;
    rig.mappings = engine_->control().rig();
    if (auto r = rig.save(midiRigPath_); !r) {
        log::warn("midi rig: {}", r.error().message);
    }
}

void Application::beginOpen(const std::filesystem::path& path, bool recheckEdits) {
    pendingOpen_ = path;
    panel_->loading.requested(path.filename().string());
    panel_->setStatus(fmt::format("Opening {}...", path.filename().string()));
    startPrepare(path, recheckEdits);
}

// ---- ADR-3072: the background open -------------------------------------------------------------------------------

void Application::startPrepare(const std::filesystem::path& path, bool recheckEdits) {
    // Another open replaces the one preparing: the last request wins.
    if (prepare_ != nullptr) {
        retirePrepare();
    }
    openRequestedAt_ = std::chrono::steady_clock::now();
    if (!backgroundOpenEnabled() || engine_ == nullptr || !isProjectDocument(path)) {
        return;
    }
    prepareGeneration_ = engine_->projectGeneration();
    prepareRevision_ = engine_->revisions().project;
    prepareRecheck_ = recheckEdits;
    prepare_ = std::make_unique<ProjectPrepare>(path);
}

bool Application::isProjectDocument(const std::filesystem::path& path) {
    // Only a project replaces the engine's whole state; anything else (audio, a scene, an environment, a recipe) is
    // added on the main thread as before. By name only: the worker reads the document and prepares nothing for a
    // .json that is not a project, so this thread never parses a 22 MB file just to decide to start it.
    std::string name = path.filename().string();
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return name.ends_with(".json") && !name.ends_with(".recipe.json");
}

void Application::serviceStudioOpen() {
    if (studioPrepare_ == nullptr || !studioPrepare_->finished()) {
        return;
    }
    PreparedProject prepared = studioPrepare_->take();
    studioPrepare_.reset();
    // Changed while it prepared: edited, or replaced by someone else. The call then refuses rather than discards.
    const bool changed = engine_->projectGeneration() != studioPrepareGeneration_ ||
                         engine_->revisions().project != studioPrepareRevision_;
    if (!prepared.cancelled) {
        engine_->adoptPrepared(std::move(prepared));
    }
    auto then = std::move(studioOpenThen_);
    studioOpenThen_ = nullptr;
    if (then) {
        then(changed);
    }
}

void Application::retirePrepare() {
    if (prepare_ == nullptr) {
        return;
    }
    prepare_->cancel();
    retiredPrepares_.push_back(std::move(prepare_));
}

void Application::reapPrepares(bool wait) {
    std::erase_if(retiredPrepares_, [wait](const std::unique_ptr<ProjectPrepare>& p) { return wait || p->finished(); });
}

void Application::commitOpen(const std::filesystem::path& path) {
    const auto started = std::chrono::steady_clock::now();
    if (prepare_ != nullptr) {
        if (prepare_->path() == path && prepare_->finished()) {
            PreparedProject prepared = prepare_->take();
            prepare_.reset();
            if (!prepared.cancelled) {
                engine_->adoptPrepared(std::move(prepared));
            }
        } else {
            retirePrepare();
        }
    }
    performOpen(path);
    const auto now = std::chrono::steady_clock::now();
    log::info("background open: '{}' committed in {:.0f} ms on the main thread, {:.0f} ms after it was asked for",
              path.filename().string(), std::chrono::duration<double, std::milli>(now - started).count(),
              std::chrono::duration<double, std::milli>(now - openRequestedAt_).count());
}

// ---- what counts as closing the project (ADR-440) --------------------------------------------
//
// Mirrors `Engine::loadFile`'s routing rather than restating it as a list of extensions to keep in
// step: anything that is not a .json is audio, a scene, an environment or a shader, and every one
// of those modifies the open project instead of replacing it. A .json is a project unless it
// announces itself as a scene document, and a recipe builds a whole new world, which discards
// everything live just as surely as a project does.
bool Application::opensADifferentProject(const std::filesystem::path& path) {
    if (world::isRecipeFile(path)) {
        return true;
    }
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext != ".json") {
        return false;
    }
    const auto parsed = readJsonFile(path); // ADR-3068: kept for the open that follows
    if (!parsed || !parsed->is_object()) {
        return false;
    }
    const nlohmann::json& doc = *parsed;
    // Not `.value("format", ...)`: it throws when the key holds a non-string (`"format": 1`), and this
    // runs before every interactive open. A non-string format is not a scene, so it is "different".
    const auto format = doc.find("format");
    return format == doc.end() || !format->is_string() ||
           format->get<std::string>() != scene::Composition::kFormatName;
}


bool Application::requestClose(ui::CloseIntent intent, std::function<void()> action,
                               const std::filesystem::path& path) {
    if (engine_->savePending()) {
        // The person's save is still being written: carried out when it has finished, and not at all if it fails.
        // Studio keeps drawing meanwhile.
        closeAfterSave_ = {intent, std::move(action), path, engine_->pendingSaveTicket()};
        return false;
    }
    if (closeGate_.busy()) {
        // A modal is already up, or a save is in flight. Dropping the second request is what keeps
        // three taps on Cmd-Q from stacking three pending quits behind one dialog.
        return false;
    }
    // ADR-2154: the one serialisation left. The revision counters are the per-frame answer; this is
    // the exact one, run once, here, where it is needed (185 ms on Neon Dreams, invisible beside the
    // load or quit it gates). Both directions:
    //   - the counters say dirty and nothing differs (an edit set back): clean, no prompt;
    //   - nothing was recorded and something differs: an editor write that bypassed the edit history
    //     when the application was touched since the save (adopted, logged with its paths -- the
    //     writer to route through EditSystem), the engine's own writeback when it was not (absorbed).
    // The ADR-440 cases the old sampler caught therefore still prompt here, recorded or not.
    const bool dirty = engine_->projectDirtyOnDemand(dirtyTouches_.touched());
    dirtyTouches_.restart();
    refreshWindowTitle();
    // ADR-3455: a quit also asks about renders it would cut short, in the same question.
    if (closeGate_.requestClose(intent, dirty, path, quitRenderWork())) {
        action();
        return true;
    }
    pendingClose_ = std::move(action);
    return false;
}

ui::RenderWork Application::quitRenderWork() const {
    ui::RenderWork work;
    if (host_ != nullptr) {
        const auto jobs = host_->unfinishedAtQuit(operator_ != nullptr ? operator_->session().jobTable().get() : nullptr);
        work = {jobs.running, jobs.waiting};
    }
    if (render_ != nullptr) {
        work.waiting += render_->queue().entries().size(); // the Render page's queue goes with the app
    }
    return work;
}

void Application::handleQuitEvent() {
    stopTakePlayback(); // the prompt is about the person's project, not the take's
    if (platform::takeSystemQuit()) {
        // ADR-3455: macOS is logging out or shutting down: nothing is asked. Unsaved work goes to the recovery copy,
        // which opening the project offers.
        if (autosaver_ != nullptr && engine_->projectDirtyOnDemand(dirtyTouches_.touched())) {
            autosaver_->keepForQuit();
            keepRecovery_ = true;
        }
        quitting_ = true;
        return;
    }
    requestClose(ui::CloseIntent::Quit, [this] { quitting_ = true; });
}

void Application::serviceCloseGate() {
    if (closeAfterSave_.ticket != nullptr && closeAfterSave_.ticket->finished) {
        CloseAfterSave waiting = std::exchange(closeAfterSave_, {});
        if (waiting.ticket->error.empty()) {
            (void)requestClose(waiting.intent, std::move(waiting.action), waiting.path);
        }
    }
    bool answered = false;
    const std::string name = engine_->projectPath().empty()
                                 ? std::string()
                                 : package::shownItem(engine_->projectPath()).filename().string();
    // ADR-2293: the shell's one app-modal policy. The unsaved-changes prompt is the app-modal Studio has today; it holds
    // the slot while it is up, so no other modal opens over it.
    if (closeGate_.state() == ui::UnsavedChangesGate::State::Prompting) {
        (void)shell_.modals().request("unsaved-changes");
    } else {
        shell_.modals().release("unsaved-changes");
    }
    if (closeGate_.prompting() && closeGate_.aboutRenders()) {
        closeGate_.setRenders(quitRenderWork()); // they go on while it asks
    }
    const ui::UnsavedAnswer answer = ui::drawUnsavedChangesModal(closeGate_, name, &answered);
    if (answered) {
        if (answer == ui::UnsavedAnswer::Discard && closeGate_.dirty() && autosaver_ != nullptr) {
            if (auto r = autosaver_->discard(); !r) {
                log::error("autosave: your last save could not be put back: {}", r.error().message);
            }
        }
        closeGate_.answer(answer);
        if (closeGate_.state() == ui::UnsavedChangesGate::State::AwaitingSave) {
            if (engine_->projectPath().empty()) {
                // Yes on a project with no path is Save As -- and Cancel in *that* dialog cancels
                // the whole close rather than falling through to discarding, which is the half of
                // this that is easy to get wrong.
                saveProjectAsForGate();
            } else {
                saveProjectTo(engine_->projectPath());
                closeGate_.saveFinished(!engine_->revisions().dirty());
            }
        }
        if (!closeGate_.busy() && closeGate_.state() == ui::UnsavedChangesGate::State::Idle) {
            // Cancel, here or in the Save As dialog. The pending action is dropped without being
            // performed and the application is exactly where it was.
            pendingClose_ = nullptr;
            if (panel_ != nullptr) {
                panel_->setStatus({});
            }
        }
    }
    if (closeGate_.takeReady()) {
        std::function<void()> action = std::move(pendingClose_);
        pendingClose_ = nullptr;
        if (action) {
            action();
        }
    }
}

void Application::saveProjectAsForGate() {
    window_->saveFileDialog(platform::Window::SaveKind::Project, [this](std::string chosen) {
        if (chosen.empty()) {
            closeGate_.saveFinished(false);
            return;
        }
        // A first save makes a package, as New Project does (ADR-3411).
        const std::filesystem::path given(chosen);
        const std::string name = package::isPackage(given) || given.extension() == ".json" ? given.stem().string()
                                                                                             : given.filename().string();
        const std::filesystem::path file = ui::studio::projectFileFor(given.parent_path(), name);
        std::error_code ec;
        if (std::filesystem::symlink_status(file.parent_path(), ec).type() != std::filesystem::file_type::not_found) {
            store_->notify({.severity = ui::studio::Severity::Error,
                            .title = "Not saved: " + file.parent_path().filename().string() + " is already there. Choose another name.",
                            .source = "Project",
                            .toast = true,
                            .overShow = true},
                           std::chrono::steady_clock::now());
            closeGate_.saveFinished(false);
            return;
        }
        saveProjectTo(file);
        closeGate_.saveFinished(!engine_->revisions().dirty());
    });
}

// ---- the window title (ADR-440) ---------------------------------------------------------------
//
// A prompt is the last line of defence, not the only signal: an artist should be able to see that
// there is something to lose without being asked. The marker is a bullet rather than an asterisk
// because macOS uses a dot in the close button for the same fact.
void Application::refreshWindowTitle() {
    if (window_ == nullptr) {
        return;
    }
    std::string title = "avgen " + api::version().engine + " - ";
    title += engine_->projectPath().empty() ? std::string("Untitled")
                                            : package::shownItem(engine_->projectPath()).filename().string();
    titleShowsDirty_ = engine_->revisions().dirty();
    if (titleShowsDirty_) {
        title += " \u2022";
    }
    window_->setTitle(title);
}

// ---- what counts as touching the application (ADR-440) ----------------------------------------
//
// **Not "an input event arrived".** The drift the absorption exists to swallow -- hero positions,
// a world effect's parameter writeback -- happens while *time advances*, which is exactly when a
// film is playing. If moving the pointer across the window counted as a touch, then watching a
// project play with a hand on the mouse would attribute the simulation to the user and the prompt
// would fire on a project nobody had edited.
//
// So the signal is `ImGui::IsAnyItemActive()` -- a slider being dragged, a field being typed in, a
// menu item under the pointer. Pointer motion over the viewport is neither. Read before
// `panel_->draw`, so it reports the state the *previous* frame's widgets left behind.
//
// ADR-2154: this no longer serialises anything. Until then it sampled the whole project every
// max(250 ms, 10x its cost) on idle frames -- 185 ms per sample on Neon Dreams' 22 MB, the editor's
// p95 frame (112-neon-dreams/02-ui-perf-investigation). The title's marker now follows the revision
// counters, an integer comparison per frame; the comparison itself runs once, at a close.
void Application::sampleProjectDirtyIfIdle() {
    if (ImGui::IsAnyItemActive()) {
        dirtyTouches_.touch();
    }
    if (engine_->revisions().dirty() != titleShowsDirty_) {
        refreshWindowTitle();
        // Said once per transition, because "the title grew a dot" is the kind of claim that is
        // true of the code and false of the running application (ADR-387).
        log::info("project {}", titleShowsDirty_ ? "has unsaved changes" : "is saved");
    }
}

void Application::serviceProjectSwitch() {
    if (engine_ == nullptr) {
        return;
    }
    const bool fromLab = projectSwitch_.expecting();
    if (auto overlays = projectSwitch_.observe(engine_->projectGeneration())) {
        resetProjectViewState(std::move(*overlays), fromLab);
    }
}

// ADR-1390. Everything the editor holds about the open project outside the engine, reset together when the engine
// opens another. The engine resets its own on the load (`Engine::loadProject`); this is the rest, and the audit table
// in docs/development/project-switch-state-2026-10.md lists what is here, what is deliberately not, and why.
void Application::resetProjectViewState(rendering::DebugViewOptions overlays, bool fromLab, bool keepHistory) {
    // The Layers panel's switches are about the project that was open: a new one starts with every layer showing.
    if (renderer_ != nullptr && !renderer_->draft().hidden.empty()) {
        rendering::DraftRequest keep = renderer_->draft();
        keep.hidden.clear();
        (void)renderer_->setDraft(keep);
        ++heldFrameViewVersion_;
    }
    if (panel_ != nullptr) {
        // The overlays: the session's, or the lab's that asked for this open.
        panel_->world.debug = std::move(overlays);
        if (fromLab) {
            panel_->world.showDebugOptions = true;
        }
        // What was selected, picked or being pointed at named objects in the project that is gone. A name can recur
        // in the next one ("ground", "hero"), which makes a stale selection worse than an empty one: it is wrong
        // *and* plausible.
        panel_->world.select({});
        panel_->world.generatorPick.reset();
        panel_->world.focusRouteSource.clear();
        panel_->world.focusRouteTarget.clear();
        // The world editor's history and selection; `openAny` did this already for the menu's opens, and this covers
        // the ones that do not come through it (an assistant's project tool).
        panel_->editor.reset(keepHistory);
        // The other panels' selections, which are names and indices into the project that is gone.
        panel_->sequence.clearSelection();
        panel_->composition.select(0);
        panel_->graphEditor.select({});
        // ADR-1100: the Live Performance numbers were measured on the previous project's frames.
        perfFrames_.clear();
        perfStats_.clear();
        perfFramesSeen_ = 0;
        perfRecord_ = LiveProfileRecord{};
    }
    if (!keepHistory) {
        edits_.clearHistory();
    }
    viewportPickPending_ = false;
    viewportGesture_ = ViewportGesture::None;
    viewportLookStarted_ = false;
    viewportNoteGesture_ = false;
    if (panel_ != nullptr) {
        panel_->leftOffEditor = false;
    }
    // Camera ids are per composition and small integers, so "look through camera 2" would look through a different
    // camera of the new project. The Editor/Film choice is the person's and is kept.
    // A project opens on the free viewpoint: a project that orbits its shot camera (camera/orbitSpeed) must not turn
    // the Inspect view with it. The shot camera is looked through on purpose, from the outline.
    viewportView_.mode = scene::ViewportCamera::Editor;
    viewportView_.camera = scene::kNoCamera;
    flyKeys_ = 0;
    flySpeed_ = 0.0f;
    viewportGlide_.cancel();
    // The selected object's recorded path (the `transformTrail` overlay) and the renderer's per-object diagnosis.
    transformHistory_.setSubject({});
    transformHistory_.clear();
    // The Director panel's preview stills were of the old project's plan.
    pendingStills_.reset();
    stillsSession_.reset();
    stillsBusy_ = false;
    stillsSlots_ = 0;
    stillsPhase_.clear();
    if (renderer_ != nullptr) {
        renderer_->setDiagnosticEntity({});
        // The renderer notices a different scene on its own; this makes the reset unconditional rather than a
        // consequence of a pointer comparison, the way a seek's is.
        renderer_->resetTemporalHistory();
    }
    // ADR-3062: what the ladder learned was about the project that is gone; the new one starts at its safe rung.
    if (panel_ != nullptr) {
        startLiveQualityForProject();
    }
}

void Application::serviceOpenSequence(int framesRendered) {
    if (panel_ == nullptr || openSequenceNext_ > options_.openSequence.size() || framesRendered <= 0 ||
        framesRendered % options_.openEvery != 0 || pendingOpen_ || closeGate_.busy()) {
        return;
    }
    const core::ProcessMemory memory = core::processMemory();
    const std::size_t index = openSequenceNext_++;
    log::info("open-sequence: {} of {} after '{}': footprint {:.1f} MB, resident {:.1f} MB", index,
              options_.openSequence.size(),
              engine_->projectPath().empty() ? std::string("(none)") : engine_->projectPath().filename().string(),
              static_cast<double>(memory.footprint) / 1048576.0, static_cast<double>(memory.resident) / 1048576.0);
    if (index == options_.openSequence.size()) {
        return; // the reading after the last open, and nothing more to open
    }
    const std::string& item = options_.openSequence[index];
    if (item.starts_with("lab:")) {
        const auto id = labs::findLab(item.substr(4));
        if (!id || !openLab_) {
            log::error("open-sequence: no lab '{}' (have: {})", item.substr(4), labs::labKeys());
            return;
        }
        log::info("open-sequence: lab {}", labs::lab(*id).title);
        openLab_(labs::lab(*id));
    } else if (item.starts_with("example:")) {
        const std::string name = item.substr(8);
        const auto it = std::find_if(bundledExamples_.begin(), bundledExamples_.end(),
                                     [&](const ExampleInfo& ex) { return ex.name == name; });
        if (it == bundledExamples_.end()) {
            log::error("open-sequence: no example named '{}'", name);
            return;
        }
        // The measurement opens directly, as it always has: the project flows are asynchronous and would let the
        // next item start before this one had loaded.
        log::info("open-sequence: example {}", name);
        loadAny(it->file);
    } else {
        log::info("open-sequence: open {}", item);
        loadAny(std::filesystem::path(item));
    }
}

void Application::servicePendingOpen() {
    reapPrepares(false);
    if (!pendingOpen_.has_value()) {
        if (!closeGate_.busy()) {
            // ADR-3072: a prepare whose open never came (its re-asked save prompt was cancelled) is let go.
            if (prepare_ != nullptr) {
                retirePrepare();
            }
            // ADR-3068: a document read for an open that never came (the save prompt was cancelled) is not kept.
            if (jsonFileHeld()) {
                forgetJsonFile();
            }
        }
        return;
    }
    const std::filesystem::path path = *pendingOpen_;
    if (prepare_ != nullptr && prepare_->path() == path) {
        // ADR-3072: still preparing. This frame runs the open project as any other, with the stage on the pill.
        if (!prepare_->finished()) {
            if (panel_ != nullptr) {
                const PrepareProgress at = prepare_->progress();
                if (!at.stage.empty()) {
                    panel_->loading.reported(at.stage, at.index, at.count);
                }
            }
            return;
        }
        pendingOpen_.reset();
        if (!prepare_->project()) {
            commitOpen(path); // not a project (a scene, an environment): added to the open one, as before
            return;
        }
        // Something else replaced the project while this one prepared (an assistant's project.open, a close):
        // swapping now would throw that away without the unsaved-changes question. The person asked for the open
        // before that happened; it is not carried out, and the status line says so.
        if (engine_->projectGeneration() != prepareGeneration_) {
            log::info("background open: '{}' not opened: another project was opened while it prepared",
                      path.filename().string());
            if (panel_ != nullptr) {
                panel_->setStatus(fmt::format("{} was not opened: another project was opened while it loaded",
                                              path.filename().string()));
            }
            retirePrepare();
            return;
        }
        // The open project was edited after the unsaved-changes question was answered: ask it again (a project with
        // nothing unsaved goes straight through).
        if (prepareRecheck_ && engine_->revisions().project != prepareRevision_) {
            log::info("background open: the open project changed while '{}' prepared; asking before replacing it",
                      path.filename().string());
            requestClose(ui::CloseIntent::OpenProject, [this, path] { commitOpen(path); }, path);
            return;
        }
        commitOpen(path);
        return;
    }
    pendingOpen_.reset();
    if (prepare_ != nullptr) {
        retirePrepare(); // a prepare for another file than the one now opening
    }
    performOpen(path);
    // The pill is cleared at the top of the next frame for this load as for every other (ADR-2297), not here: a
    // clear beside one caller is what left every other caller's load stuck on "Finishing (9/9)".
}

void Application::performOpen(const std::filesystem::path& path) {
    auto r = openAny(path);
    forgetJsonFile(); // ADR-3068: the open is over, whichever way it went; its document lives on only in the project
    // ADR-1063: a switch between live scenes keeps the performer's response, as offsets from the new scene's own
    // defaults. Applied before the dirty baseline restarts, so it is part of what the scene opened as.
    if (carryResponse_) {
        if (r && engine_ != nullptr) {
            applyResponse(*carryResponse_, engine_->params());
        }
        carryResponse_.reset();
    }
    // Whatever happens below, the attribution window starts again here: a load resets the engine's
    // baseline, and the click that asked for the load is not an edit to what just arrived.
    dirtyTouches_.restart();
    if (!r) {
        log::error("open '{}': {}", path.string(), r.error().message);
        if (panel_) {
            panel_->setStatus(r.error().message);
        }
        projectSwitch_.cancelExpected(); // a lab whose fixture failed to open leaves no overlays behind
        // ADR-2164: a project open that fails either changed nothing (the title is already right) or left an empty
        // untitled project (the message shown above says so, and serviceProjectSwitch resets the workspace when the
        // project generation moved); the title follows the engine either way, so it never names a file the session
        // no longer has open.
        refreshWindowTitle();
        return;
    }
    if (panel_) {
        panel_->setStatus({});
    }
    if (!engine_->projectPath().empty() && std::filesystem::absolute(engine_->projectPath()) == std::filesystem::absolute(path)) {
        rememberProject(path);
    } else {
        // Something added to the open project rather than replacing it -- audio, a scene, an
        // environment. It changed the project, so the next idle sample will find it and the title
        // will grow its marker; the title is refreshed here so the *name* is right immediately.
        refreshWindowTitle();
    }
}

const rendering::DebugViewOptions& Application::debugOptions() const {
    return panel_ != nullptr ? panel_->world.debug : cliDebug_;
}

Result<void> Application::applyDebugDraw() {
    if (options_.debugDraw.empty()) {
        return {};
    }
    rendering::DebugViewOptions& d = cliDebug_;
    const std::pair<std::string_view, bool*> known[] = {
        {"beams", &d.beams},
        {"entityOrigins", &d.entityOrigins},
        {"entityBounds", &d.entityBounds},
        {"entityIds", &d.entityIds},
        {"skeletons", &d.skeletons},
        {"worldAxes", &d.worldAxes},
        {"frustum", &d.frustum},
        {"transformTrail", &d.transformTrail},
        {"points", &d.points},
        {"bounds", &d.bounds},
        {"normals", &d.normals},
        {"splines", &d.splines},
        // The three labs' own overlays. Absent until now, which meant the switches the LOD and
        // Shadow Labs added were reachable only from an ImGui checkbox -- and a headless render is
        // the one context where a checkbox does not exist. An overlay a file cannot ask for is an
        // overlay nobody diagnosing from a rendered frame can use.
        //
        // (`culling` used to be named here as a deliberate omission -- a field nothing read, whose
        // command-line name would have been a promise the application does not keep. ADR-421
        // deleted the field: the same argument applies to the checkbox that DID exist for it, and
        // what it promised to draw is what the `lod` overlay already draws, in purple.)
        {"lod", &d.lod},
        {"shadowCascades", &d.shadowCascades},
        {"shadowCascadeSlices", &d.shadowCascadeSlices},
        {"shadowCasters", &d.shadowCasters},
        {"lights", &d.lights},
        {"lightClusters", &d.lightClusters},
        {"wind", &d.wind},          // ADR-382 section 19
        {"vortex", &d.vortex},
        {"crowd", &d.crowd},        // ADR-2228
    };
    std::string enabled;
    std::stringstream stream(options_.debugDraw);
    std::string name;
    while (std::getline(stream, name, ',')) {
        while (!name.empty() && std::isspace(static_cast<unsigned char>(name.front()))) name.erase(name.begin());
        while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) name.pop_back();
        if (name.empty()) {
            continue;
        }
        bool found = false;
        for (const auto& [key, flag] : known) {
            if (key == name) {
                *flag = true;
                found = true;
                break;
            }
        }
        if (!found) {
            std::string all;
            for (const auto& [key, flag] : known) {
                all += (all.empty() ? "" : ", ") + std::string(key);
            }
            return fail("--debug-draw: unknown overlay '{}' (have: {})", name, all);
        }
        enabled += (enabled.empty() ? "" : ", ") + name;
    }
    // Printed, because an overlay that legitimately draws nothing -- no particles in the scene, no
    // entity selected -- is indistinguishable from one that was never switched on.
    log::info("--debug-draw: {}", enabled);
    return {};
}

Result<void> Application::ensureFinalTexture(std::uint32_t width, std::uint32_t height) {
    if (finalTexture_ && finalWidth_ == width && finalHeight_ == height) {
        return {};
    }
    wgpu::TextureDescriptor desc{};
    desc.label = "final";
    desc.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc;
    desc.dimension = wgpu::TextureDimension::e2D;
    desc.size = {width, height, 1};
    desc.format = wgpu::TextureFormat::BGRA8Unorm;
    finalTexture_ = context_->device().CreateTexture(&desc);
    if (!finalTexture_) {
        return fail("cannot create the {}x{} final texture", width, height);
    }
    finalView_ = finalTexture_.CreateView();
    finalWidth_ = width;
    finalHeight_ = height;
    return {};
}

void Application::serviceRenderPreview() {
    servicePreviewFrame();
    // The host has dropped an API render (it finished, failed or was cancelled) once only this copy is left, and the
    // frame it wrote last was collected just above: let the job, its engine and its readback ring go.
    if (apiJob_ != nullptr && apiJob_.use_count() == 1) {
        apiJob_.reset();
    }
}

void Application::servicePreviewFrame() {
    if (panel_ == nullptr) {
        return;
    }
    ui::RenderFramePreview& view = renderPreview_;
    // A new job -- or the same panel after the last one was released -- starts from nothing. The
    // alternative is the previous render's last frame sitting under a running progress bar as
    // though it were this render's first, which is the exact failure a preview exists to not have.
    //
    // Compared by `RenderJob::id()` and not by the pointer. Running a queue starts the next job in
    // the same UI frame the last one finished, inside the `if (complete)` branch and *after* this
    // function has already recorded the old job -- so the address can be reused and the comparison
    // below would say "same job" about a different render.
    // The API render the Render workspace (or the assistant) started.
    RenderJob* const job = apiJob_.get();
    const std::uint64_t id = job != nullptr ? job->id() : 0;
    if (id != renderPreviewJobId_) {
        renderPreviewJobId_ = id;
        if (job != nullptr) {
            view.width = 0;
            view.height = 0;
            view.index = 0;
            view.hash = 0;
            view.dropped = 0;
        }
    }
    view.live = job != nullptr;
    if (job == nullptr) {
        return;
    }
    // The toggle is pushed every frame rather than on its edge: the panel writes the bool straight
    // through (there is no hook to set a dirty bit in), and a render started while it was off has
    // to pick it up when it is turned on mid-render.
    job->setPreviewEnabled(view.enabled);
    if (!view.enabled || !job->takePreview(renderPreviewFrame_)) {
        return;
    }
    const RenderJob::FramePreview& f = renderPreviewFrame_;
    if (!f.valid() || f.width > kRenderPreviewAtlas || f.height > kRenderPreviewAtlas) {
        return;
    }
    if (!renderPreviewTexture_) {
        wgpu::TextureDescriptor desc{};
        desc.label = "render-frame-preview";
        desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
        desc.dimension = wgpu::TextureDimension::e2D;
        desc.size = {kRenderPreviewAtlas, kRenderPreviewAtlas, 1};
        desc.format = wgpu::TextureFormat::RGBA8Unorm;
        renderPreviewTexture_ = context_->device().CreateTexture(&desc);
        if (!renderPreviewTexture_) {
            log::warn("render preview: cannot create the {0}x{0} preview texture; the Render workspace "
                      "will not show frames", kRenderPreviewAtlas);
            view.enabled = false;
            return;
        }
        renderPreviewView_ = renderPreviewTexture_.CreateView();
    }
    wgpu::TexelCopyTextureInfo dst{};
    dst.texture = renderPreviewTexture_;
    dst.origin = {0, 0, 0};
    wgpu::TexelCopyBufferLayout layout{};
    layout.bytesPerRow = f.width * 4;
    layout.rowsPerImage = f.height;
    const wgpu::Extent3D extent{f.width, f.height, 1};
    context_->queue().WriteTexture(&dst, f.rgba.data(), f.rgba.size(), &layout, &extent);
    view.texture = reinterpret_cast<std::uint64_t>(renderPreviewView_.Get());
    view.u1 = static_cast<float>(f.width) / static_cast<float>(kRenderPreviewAtlas);
    view.v1 = static_cast<float>(f.height) / static_cast<float>(kRenderPreviewAtlas);
    view.width = f.width;
    view.height = f.height;
    view.sourceWidth = f.sourceWidth;
    view.sourceHeight = f.sourceHeight;
    view.index = f.index;
    view.hash = f.hash;
    view.linearSource = f.linearSource;
    view.dropped = job->previewDropped();
}

void Application::serviceDirectorStills() {
    if (panel_ == nullptr || context_ == nullptr || shaders_ == nullptr) {
        return;
    }
    ui::DirectorPanel::Stills& view = panel_->director.stills;
    // One fixed atlas, created once and written in place (the render preview's rule, ADR-320: a new
    // texture per request would make ImGui cache a bind group per request).
    constexpr std::uint32_t kAtlas = 1024;
    constexpr std::uint32_t kW = 256;
    constexpr std::uint32_t kH = 144;
    constexpr std::uint32_t kColumns = kAtlas / kW;
    constexpr std::uint32_t kCapacity = kColumns * (kAtlas / kH);
    if (!stillsSession_) {
        stillsSession_ = std::make_unique<StillsSession>(*context_, *shaders_, std::filesystem::temp_directory_path());
    }
    const StillsSession::Progress p = stillsSession_->step(!engine_->performing());
    stillsBusy_ = p.busy;
    if (!p.phase.empty() && p.phase != stillsPhase_) {
        stillsPhase_ = p.phase;
        log::info("director stills: {} ({} of {})", p.phase, p.done, p.total);
    }
    std::vector<ShotStill> fresh = stillsSession_->takeNew();
    if (p.task.empty() || p.task != view.task) {
        fresh.clear();
    }
    for (const ShotStill& s : fresh) {
        if (s.framing.known) {
            log::info("director stills: '{}' at {:.3f}s: {} at ({:.2f}, {:.2f}), {:.1f} m{}", s.shot, s.seconds, s.subject,
                      s.framing.x, s.framing.y, s.framing.distance,
                      s.framing.note.empty() ? std::string() : " -- " + s.framing.note);
        }
        if (stillsSlots_ >= kCapacity || s.image.width != kW || s.image.height != kH) {
            continue;
        }
        if (!stillsTexture_) {
            wgpu::TextureDescriptor desc{};
            desc.label = "director-stills";
            desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
            desc.dimension = wgpu::TextureDimension::e2D;
            desc.size = {kAtlas, kAtlas, 1};
            desc.format = wgpu::TextureFormat::RGBA8Unorm;
            stillsTexture_ = context_->device().CreateTexture(&desc);
            if (!stillsTexture_) {
                view.note = "stills: cannot create the atlas texture";
                break;
            }
            stillsView_ = stillsTexture_.CreateView();
        }
        const std::uint32_t x = (stillsSlots_ % kColumns) * kW;
        const std::uint32_t y = (stillsSlots_ / kColumns) * kH;
        wgpu::TexelCopyTextureInfo dst{};
        dst.texture = stillsTexture_;
        dst.origin = {x, y, 0};
        wgpu::TexelCopyBufferLayout layout{};
        layout.bytesPerRow = kW * 4;
        layout.rowsPerImage = kH;
        const wgpu::Extent3D extent{kW, kH, 1};
        context_->queue().WriteTexture(&dst, s.image.rgba.data(), s.image.rgba.size(), &layout, &extent);
        const float a = static_cast<float>(kAtlas);
        view.byItem[s.item] = ui::DirectorPanel::Still{static_cast<float>(x) / a, static_cast<float>(y) / a,
                                                       static_cast<float>(x + kW) / a, static_cast<float>(y + kH) / a,
                                                       s.seconds, s.framing.known ? s.framing.note : std::string()};
        view.texture = reinterpret_cast<std::uint64_t>(stillsView_.Get());
        view.width = static_cast<float>(kW);
        view.height = static_cast<float>(kH);
        ++stillsSlots_;
    }
    if (p.task.empty() || p.task != view.task) {
        // not this panel's current request
    } else if (p.busy) {
        view.note = fmt::format("stills: {} ({} of {} done); the editor stays live", p.phase, p.done, p.total);
    } else if (p.failed) {
        view.note = "stills: " + p.phase;
    } else if (p.phase == "done") {
        const std::string note = fmt::format("{} still(s) from a scratch copy in {:.1f} s ({:.0f} ms of it on the "
                                             "editor's frames); your project was not touched",
                                             p.done, stillsSession_->wallMs() / 1000.0, stillsSession_->mainThreadMs());
        if (view.note != note) {
            view.note = note;
            log::info("director stills: {}", note);
        }
    }
    // A new request only after this frame's results are collected, so a finished request's stills
    // are never dropped by the next one; and the request is copied, not moved, until it is taken.
    if (pendingStills_) {
        // The cache key: the project's file, the composition it has, and its history state with the
        // panel's own preview taken off -- any edit, undo, load or save-as moves it (ADR-764).
        const std::string key = fmt::format("{}|{}|{}", engine_->projectPath().generic_string(),
                                            static_cast<const void*>(engine_->composition()),
                                            panel_->director.baseState());
        if (stillsSession_->request(*engine_, key, pendingStills_->first, pendingStills_->second, kW, kH)) {
            view.task = pendingStills_->first;
            view.byItem.clear();
            stillsSlots_ = 0;
            pendingStills_.reset();
        }
    }
}

void Application::applyOutputsFromProject() {
    // The project's windows only: a running projection (ADR-1026) is this machine's and survives a project load.
    outputs_.closeProjectOutputs();
    if (auto r = outputs_.fromJson(engine_->outputsJson()); !r) {
        log::warn("outputs: {}", r.error().message);
    }
}

void Application::storeOutputsToProject() {
    engine_->setOutputsJson(outputs_.toJson());
    // The last thing before a save, so a headless run that never reaches the frame loop's
    // `syncDirectorSettings` -- `--direct --director=... --save-project` -- still records the
    // direction it was given rather than the defaults it never used.
    syncDirectorSettings();
}

Result<std::string> Application::submitRenderJob(const std::filesystem::path& project, RenderSettings settings,
                                                 int maxFramesPerStep) {
    if (host_ == nullptr) {
        return fail("no render host");
    }
    const nlohmann::json request{{"project", project.string()},
                                 {"output", settings.outputPath.string()},
                                 {"width", settings.width},
                                 {"height", settings.height},
                                 {"fps", settings.fps}};
    const std::string id = studioJobs_->create("studio.render", "sequence", request, project.string());
    LocalRenderJob job;
    job.project = project;
    job.settings = std::move(settings);
    job.debug = debugOptions();
    job.maxFramesPerStep = maxFramesPerStep;
    job.onStarted = [this](std::shared_ptr<RenderJob> started) { job_ = std::move(started); }; // runRenderToEnd's progress
    api::LocalJobSubmission submission;
    submission.table = studioJobs_;
    submission.jobId = id;
    submission.prepare = [this, job = std::move(job)]() mutable -> Result<std::unique_ptr<api::GpuRenderJob>> {
        if (gpu_ == nullptr) {
            gpu_ = dynamic_cast<GpuRenderBackend*>(host_->backend());
        }
        if (gpu_ == nullptr) {
            return fail("the host has no GPU half");
        }
        return gpu_->createLocal(std::move(job));
    };
    if (auto refused = host_->submitLocal(std::move(submission))) {
        studioJobs_->discard(id);
        return fail("{}", refused->message);
    }
    return id;
}

// The one way a project reaches the disk from the editor. Cmd-S, Save As and the unsaved-changes
// modal's Yes all come through here, so "what counts as a successful save" cannot have two answers
// (ADR-440) -- and `Engine::saveProject` is what clears the dirty state, so the gate reading
// `revisions().dirty()` afterwards is reading the save's own verdict rather than a second one.
void Application::saveProjectTo(const std::filesystem::path& path) {
    storeOutputsToProject();
    if (auto r = engine_->saveProject(path); !r) {
        log::error("save project: {}", r.error().message);
        if (store_ != nullptr) { // the panel's status line is not on screen in every workspace
            store_->notify({.severity = ui::studio::Severity::Error,
                            .title = "Not saved: " + r.error().message,
                            .source = "Project",
                            .toast = true,
                            .overShow = true},
                           std::chrono::steady_clock::now());
        }
        if (panel_ != nullptr) {
            panel_->setStatus(r.error().message);
        }
        return;
    }
    if (panel_ != nullptr) {
        panel_->setStatus("saved " + path.filename().string());
    }
    // `Engine::saveProject` set `savedAt`: the edit history's states remember their revisions, so an
    // undo back to this one is clean again without being told (ADR-2154).
    rememberProject(path);
    // The baseline has just moved, so the window this attributes over starts here. Without this,
    // the click that asked for the save would be attributed to whatever the engine wrote next.
    dirtyTouches_.restart();
    refreshWindowTitle();
}

void Application::rememberProject(const std::filesystem::path& path) {
    if (context_ && shaders_) {
        applyOutputsFromProject();
        if (auto r = outputs_.open(*context_, *shaders_); !r) {
            log::warn("outputs: {}", r.error().message);
        }
    }
    recent_.opened(path, std::chrono::duration_cast<std::chrono::seconds>(
                             std::chrono::system_clock::now().time_since_epoch()).count());
    if (auto r = recent_.save(); !r) {
        log::warn("recent files: {}", r.error().message);
    }
    if (panel_) {
        panel_->recentProjects = recent_.presentPaths();
        if (!engine_->projectSceneError().empty()) {
            // Not "N project warning(s): ..." with the cause somewhere in the first of them: the
            // whole world failed to load, and what is on screen is not the project's scene (QA
            // pass, 2026-09-28: GV3 opened outside the repository showed the orb and no error).
            log::error("project '{}': its scene did not load: {}", path.filename().string(),
                       engine_->projectSceneError());
            panel_->setStatus("The project's scene can't be read, so this is not it. " +
                              ui::fileTroubleInWords(engine_->projectSceneError()));
        } else if (!engine_->projectWarnings().empty()) {
            const std::vector<std::string>& all = engine_->projectWarnings();
            const auto said = ui::warningWords(all.front());
            panel_->setStatus((all.size() > 1 ? std::to_string(all.size()) + " things need attention. " : std::string()) +
                              (said ? said->sentence : all.front()));
        }
    }
    refreshWindowTitle();
}

namespace {
Result<void> writeCapture(const gpu::Image8& image, const std::filesystem::path& path) {
    if (path.extension() == ".png") {
        return assets::writePng(path, image.width, image.height, image.rgba);
    }
    return gpu::writePpm(image, path);
}
} // namespace

Result<void> Application::captureFrame(const FrameTime& time, const std::filesystem::path& path) {
    const std::uint32_t w = window_ ? window_->pixelWidth() : 1280;
    const std::uint32_t h = window_ ? window_->pixelHeight() : 720;
    const rendering::ShaderFrameInputs shaderInputs{&engine_->shaderLayers(),
                                                    engine_->hasFrame() ? &engine_->latestFrame() : nullptr,
                                                    engine_->barPhase(), &engine_->waveform()};
    auto image = renderer_->renderToImage(engine_->scene(), time, w, h, &shaderInputs);
    if (!image) {
        return std::unexpected(image.error());
    }
    if (auto r = writeCapture(*image, path); !r) {
        return r;
    }
    log::info("captured frame {} ({}x{}) to {}", time.frameIndex, w, h, path.string());
    return {};
}

namespace {
// Mimics a user dragging controls: the same calls the ControlPanel makes, chosen at random.
void stressStep(Engine& engine, Rng& rng, std::uint64_t frame) {
    const float roll = rng.nextFloat();
    auto& params = engine.params();
    if (roll < 0.35f && params.size() > 0) {
        auto* p = params.ordered()[static_cast<std::size_t>(rng.nextFloat() * static_cast<float>(params.size())) % params.size()];
        for (std::size_t c = 0; c < p->componentCount(); ++c) {
            p->setBaseComponent(c, rng.range(p->softMin(c), p->softMax(c)));
        }
    } else if (roll < 0.50f) {
        engine.seekSeconds(static_cast<double>(rng.nextFloat()) * engine.durationSeconds());
    } else if (roll < 0.60f) {
        engine.setVolume(rng.nextFloat());
    } else if (roll < 0.80f && !engine.modulator().routes().empty()) {
        auto& routes = engine.modulator().routes();
        auto& r = routes[static_cast<std::size_t>(rng.nextFloat() * static_cast<float>(routes.size())) % routes.size()];
        r.amount = rng.range(-3.0f, 6.0f);
        r.enabled = rng.nextFloat() > 0.2f;
    } else if (roll < 0.85f) {
        engine.modulator().masterGain = rng.range(0.0f, 3.0f);
    } else if (roll < 0.90f) {
        engine.togglePlay();
    } else if (roll < 0.93f) {
        engine.stop();
        if (auto r = engine.play(); !r) {
            log::debug("stress play: {}", r.error().message);
        }
    } else if (roll < 0.96f) {
        engine.seekSeconds(engine.positionSeconds() + (static_cast<double>(rng.nextFloat()) - 0.5) * 10.0);
    } else if (frame % 97 == 0) {
        engine.seekSeconds(engine.durationSeconds()); // jump to the very end
    }
}
// AVGEN_SLOW_PHASE_MS=<ms>: a phase that takes longer than this names, in the log, whatever the
// scripted interaction wrote on that frame. Turning "changing a property costs 200 ms" into the
// name of the property is otherwise guesswork, and guesswork is how a performance pass ends up
// optimising something that was never the problem.
double slowPhaseMs() {
    static const double threshold = [] {
        const char* env = std::getenv("AVGEN_SLOW_PHASE_MS");
        return env != nullptr ? std::atof(env) : 0.0;
    }();
    return threshold;
}

std::string describeWrites(const UiScript& script) {
    std::string out;
    for (const std::string& w : script.lastWrites()) {
        out += w + " ";
    }
    return out.empty() ? std::string("(nothing)") : out;
}

} // namespace


// ---- viewport interaction (ADR-068) -------------------------------------------------------------

// ---- what the viewport is looking through (ADR-391) ---------------------------------------------
//
// The user's choice, narrowed by what the canvas is currently being used for. Two things overrule
// it, and both are cases where the person is looking at the deliverable rather than at the world:
//
//   * **A preview mode that shows the output frame.** Workspace is the flexible canvas -- the
//     editor's window on the world -- and Output Frame and Preview are the picture that renders.
//     An editor viewpoint inside them would be a lie about what the render contains, which is the
//     one thing those modes exist to tell the truth about. So: Workspace navigates, Output Frame
//     composes, and a drag in Output Frame still moves the film's camera exactly as it used to.
//   * **An open output or share.** `presentAll` and `TextureShare::publish` are handed
//     `finalTexture_` -- the live viewport's own render target -- so whatever the canvas is showing
//     is on the projector or in the Syphon feed. While anything is watching, the canvas shows the
//     film. Flying the editor viewpoint without disturbing a live output needs a second render of
//     the film per frame, which is real GPU cost and a separate piece of work; what must not happen
//     is that it *looks* like it works and quietly re-frames somebody's show.
//
// A scene with no composition has no editor viewpoint to offer (the override lives on
// `Composition`), and answers Film -- which is what those scenes have always done.
scene::ViewportView Application::effectiveViewportView() const {
    if (engine_ == nullptr || engine_->composition() == nullptr) {
        return {};
    }
    // ADR-2870: Inspect and Edit draw no output frame (drawInspectCanvas), so the preview mode is not theirs to apply. A
    // saved Output Frame mode used to pin their canvas to the film unseen: the viewpoint menu and the fly keys did nothing.
    if (ui::viewportShowsFilm(viewportView_.showsFilm(),
                              panel_ != nullptr && !viewportKeepsFilm() && ui::modeShowsOutputFrame(panel_->preview.mode),
                              outputs_.openCount() > 0 || share_.isOpen() || showInProgress(),
                              /*hasComposition=*/true)) {
        return {};
    }
    return viewportView_;
}

void Application::applyViewportView() {
    if (engine_ == nullptr) {
        return;
    }
    if (scene::Composition* comp = engine_->composition()) {
        comp->setViewportView(effectiveViewportView());
    }
}

// ---- the viewport's pose, wherever it lives -----------------------------------------------------
//
// One seam, two destinations. Which one is chosen is `effectiveViewportView`'s answer and not the
// caller's business: a drag, the wheel and frame-selected all say "here is where the view should
// be now" and none of them should have to know whether that is an edit to the film.
namespace {
// The editor's own viewpoint, when there is one to move. Null in Film mode, over a scene with no
// composition, or while an output is watching -- in which case the pose lives in `camera/*`.
[[nodiscard]] scene::Composition* editorViewpointOwner(Engine* engine, const scene::ViewportView& view) {
    if (engine == nullptr || view.showsFilm()) {
        return nullptr;
    }
    return engine->composition();
}
} // namespace

CameraPose Application::viewportPose() const {
    CameraPose pose;
    if (engine_ == nullptr) {
        return pose;
    }
    const scene::ViewportView view = effectiveViewportView();
    if (const scene::Composition* comp = engine_->composition(); comp != nullptr && !view.showsFilm()) {
        // The editor's pose, or -- if it has not been seeded yet, or the viewport is pinned to an
        // authored rig -- the frame that is actually on screen. Reading the live frame rather than
        // a default is what makes the first drag after a mode change continue from what you were
        // looking at instead of jumping to wherever the unseeded pose happened to be.
        if (view.mode == scene::ViewportCamera::Editor && comp->editorCameraSeeded()) {
            pose.eye = comp->editorCamera().position;
            pose.target = comp->editorCamera().target;
        } else {
            pose.eye = engine_->scene().camera.position;
            pose.target = engine_->scene().camera.target;
        }
        return pose;
    }
    pose.eye = engine_->scene().camera.position;
    pose.target = engine_->scene().camera.target;
    if (auto* p = engine_->params().find("camera/position")) {
        if (auto* v = dynamic_cast<params::Parameter<glm::vec3>*>(p)) {
            pose.eye = v->value();
        }
    }
    if (auto* p = engine_->params().find("camera/target")) {
        if (auto* v = dynamic_cast<params::Parameter<glm::vec3>*>(p)) {
            pose.target = v->value();
        }
    }
    return pose;
}

void Application::setViewportPose(const CameraPose& pose) {
    if (engine_ == nullptr || showInProgress()) { // ADR-3343: nothing moves a camera while the show is on
        return;
    }
    // Every gesture that moves the camera ends here, so a person looking around during a speed measurement gets the
    // picture back.
    profileCameraMoved_ = profileCameraMoved_ || profilePause_->running();
    const scene::ViewportView view = effectiveViewportView();
    if (scene::Composition* comp = editorViewpointOwner(engine_.get(), view)) {
        // **Not `camera/*`.** This is the whole of ADR-391 in three lines: a navigation gesture
        // writes a pose the film does not own, so there is nothing for it to destroy and nothing
        // for a save to photograph. Moving the view while pinned to a rig takes the viewport off
        // that rig and onto its own viewpoint, starting from the rig's frame -- a person who drags
        // has stopped looking *through* something and started looking *around*.
        scene::CameraPose next = comp->editorCamera();
        next.position = pose.eye;
        next.target = pose.target;
        if (view.mode == scene::ViewportCamera::Through) {
            next.fovDegrees = glm::degrees(engine_->scene().camera.fovYRadians);
            next.focalLength = 0.0f;
            viewportView_.mode = scene::ViewportCamera::Editor;
            viewportView_.camera = scene::kNoCamera;
            if (panel_ != nullptr) {
                panel_->setStatus("the editor viewpoint took over from the camera you were looking "
                                  "through -- the film is unchanged");
            }
        } else if (!comp->editorCameraSeeded()) {
            next.fovDegrees = glm::degrees(engine_->scene().camera.fovYRadians);
        }
        comp->setEditorCamera(next);
        return;
    }
    if (viewportKeepsFilm()) {
        // ADR-2365: the film's camera is a project value, and Inspect and Edit's canvas never move it. Reached only while
        // an output forces the canvas onto the film (ensureFreeCamera moved every other case to the editor viewpoint).
        if (panel_ != nullptr) {
            panel_->setStatus("the canvas shows the film because an output is watching; looking around does not move it");
        }
        return;
    }
    if (auto* p = engine_->params().find("camera/position")) {
        if (auto* v = dynamic_cast<params::Parameter<glm::vec3>*>(p)) {
            v->setBase(pose.eye);
        }
    }
    if (auto* p = engine_->params().find("camera/target")) {
        if (auto* v = dynamic_cast<params::Parameter<glm::vec3>*>(p)) {
            v->setBase(pose.target);
        }
    }
}

void Application::ensureFreeCamera(bool deliberate) {
    if (engine_ == nullptr || showInProgress()) {
        return;
    }
    // **ADR-391: off the path of an ordinary drag.**
    //
    // Everything below this guard is about taking the film's camera away from whoever is driving
    // it, and that is only what a gesture means when the frame on screen *is* the film's. When the
    // viewport is showing its own viewpoint, a drag moves a pose the film does not own: there is no
    // director to stand down, no track to remove, nothing to lose and so nothing to defend. The
    // lock ADR-386 added is still here and still correct -- it just is not in the way of navigating
    // any more, which was its entire cost.
    if (!effectiveViewportView().showsFilm()) {
        return;
    }
    // ADR-2365: Inspect never moves the film's camera. A gesture there while the canvas shows the film switches to the
    // editor viewpoint first, from the frame on screen; while an output forces the film, `setViewportPose` refuses.
    if (viewportKeepsFilm()) {
        if (!viewportView_.showsFilm()) {
            return; // forced: setViewportPose refuses the move
        }
        viewportView_ = scene::ViewportView{scene::ViewportCamera::Editor, scene::kNoCamera};
        applyViewportView();
        if (panel_ != nullptr) {
            panel_->setStatus("Looking around from the editor viewpoint -- the film's camera is unchanged");
        }
        return;
    }
    // The lock, and it is FIRST, before anything below mutates.
    //
    // It sat after the free-roam block to begin with, which was a half-applied state: a locked drag
    // still copied the live pose onto `camera/position`'s base, then
    // refused to stand the director down and told the user nothing had happened. A refusal that
    // changes the project anyway is worse than no refusal, because now the message is wrong too.
    //
    // So a locked, incidental gesture is a complete no-op plus a sentence saying how to ask
    // properly. What the brief's §7 called the bargain -- "while the cut is locked, the viewport
    // cannot move the camera at all" -- is no longer the price of it, because there IS a separate
    // editor camera now (ADR-391) and the guard above sends every ordinary gesture to it. All this
    // refuses is the narrower thing it always meant to: moving the *film's* camera by hand, on a
    // project whose cut is baked, without saying so.
    //
    // And it still asks what would actually be lost rather than assuming there is something. The two
    // halves are independent: ADR-391 narrowed WHICH gestures reach this refusal, and the bake count
    // decides whether the refusal is worth making at all. On the Tree of Life -- 0 camera tracks, 0
    // aim-follow entries, 0 shot spans -- there is nothing to defend and the answer is yes either way.
    if (cameraDirection_.directed &&
        !ui::viewportMayReleaseDirector(true, deliberate,
                                        directedCameraBakeSize(*engine_) > 0)) {
        if (panel_ != nullptr) {
            panel_->setStatus("this frame is the film's and its cut is baked. Switch the canvas to "
                              "the editor viewpoint to fly without touching it, or choose "
                              "Camera > Disable Auto-director to take the camera (the cut is kept; "
                              "Resume Director puts it back).");
        }
        if (!cameraLockAnnounced_) {
            cameraLockAnnounced_ = true;
            log::info("viewport: camera locked; a drag will not stand the director down "
                      "({} aim-follow, {} shot span(s) protected)",
                      engine_->composition() != nullptr ? engine_->composition()->aimFollow().size() : 0,
                      engine_->shotSpans().size());
        }
        return;
    }
    // **Stand the director's camera down, if one of its rigs has the frame.**
    //
    // This function's original job was to stop the *timeline* replacing `camera/position` on the
    // next frame -- correct when there was one camera and the only way to be "directed" was to have
    // tracks baked onto it. Under ADR-245 a shot can put an authored *rig* on screen instead, and
    // then removing the main camera's tracks achieves nothing at all: the viewport's drag moves a
    // camera that is not the one being displayed, so the mouse appears dead and there is no gesture
    // that recovers. Reported as "there is no reliable way to leave the director camera and freely
    // navigate the world", which is exactly right.
    //
    // Reaching for the camera is asking for it back, and now that means both halves.
    //
    // The free-roam flag that used to be set here is gone (ADR-391): it pinned the frame to the
    // MAIN camera, and the main camera *is* `camera/*`, so it never stopped a gesture writing the
    // film -- it only chose which of the film's cameras was written. What it did that is still
    // worth doing is the pose copy: the main camera picks up where the shot left off, so handing
    // the camera back does not teleport the frame. `releaseDirectedCamera` below removes the
    // director's shots, so the film resolves to the main camera on the next frame by itself.
    if (scene::Composition* comp = engine_->composition();
        comp != nullptr && comp->activeCamera().camera != scene::kMainCamera) {
        const scene::Camera& live = engine_->scene().camera;
        if (auto* p = engine_->params().find("camera/position")) {
            for (std::size_t c = 0; c < 3; ++c) {
                p->setBaseComponent(c, live.position[c]);
            }
        }
        if (auto* t = engine_->params().find("camera/target")) {
            for (std::size_t c = 0; c < 3; ++c) {
                t->setBaseComponent(c, live.target[c]);
            }
        }
        log::info("viewport: taking the film's camera over from '{}'", comp->activeCamera().name);
        if (panel_ != nullptr) {
            panel_->setStatus("the film's camera is yours -- the director's cut is parked, and "
                              "Resume Director puts it back");
        }
    }
    // The viewport is about to move the camera by hand, so whoever else was driving it stops now.
    //
    // Without this a drag under a directed camera wrote `camera/position` and the timeline replaced
    // it on the very next frame: the mouse appeared to do nothing, and the way out was a menu item
    // you had to know was there. Reaching for the camera *is* asking for it back.
    //
    // Only the director's own tracks go. Automation somebody authored is their work, and deleting it
    // because a pointer moved would be a far worse surprise than a camera that does not budge; the
    // gesture that meets one of those says so instead (see `handleViewportEvent`).
    if (cameraDirection_.directed) {
        const std::size_t parked = releaseDirectedCamera(*engine_, cameraDirection_);
        log::info("viewport: took the camera back from the director ({} track(s) parked)", parked);
        if (panel_ != nullptr) {
            panel_->setStatus("camera handed back to the viewport -- the cut is kept, and Resume "
                              "Director puts it back");
        }
    }
    auto* p = engine_->params().find("camera/mode");
    auto* mode = dynamic_cast<params::Parameter<int>*>(p);
    if (mode == nullptr || mode->value() == 1) {
        return;
    }
    // Orbit mode ignores position and target entirely and circles the scene bounds, so a drag in
    // orbit mode moves the two parameters this writes and changes nothing on screen. Switching is
    // the only way the gesture can mean anything, and it is said out loud because it is a change to
    // the project the user did not ask for in so many words.
    mode->setBase(1);
    if (!viewportFreeModeAnnounced_) {
        viewportFreeModeAnnounced_ = true;
        log::info("viewport: camera switched to free mode so the mouse can move it");
    }
}

void Application::handleViewportEvent(const SDL_Event& event) {
    if (engine_ == nullptr) {
        return;
    }
    // SDL reports mouse positions in points, relative to the window's client area. The render
    // target is in pixels and covers the *canvas*, not the window. Two conversions, and both are
    // silent when they are wrong:
    //
    //  - points to pixels. On a retina display those differ by two, and picking without the
    //    conversion lands in the top-left quarter of the frame.
    //  - window to canvas. The canvas is inset by the left column and the menu bar, so a click
    //    converted without subtracting the canvas origin lands short by exactly that inset. The
    //    picture still moves, the click still picks *something*, and the error grows with the
    //    width of the left-hand panel -- which is the kind of wrong that survives a demo.
    const auto scale = [this]() { return std::max(window_->pixelScale(), 1e-3f); };

    // The world editor gets first refusal on the left button (ADR-092). It says so when the pointer
    // is over a gizmo handle, mid-drag, mid-box or in Place mode -- all the cases where a left drag
    // means something to the editor. A drag that started on a handle and orbited the camera instead
    // is the single most infuriating thing a viewport can do, and it is the default outcome unless
    // somebody asks this question in this order. The other buttons are always the camera's, so
    // looking around never stops being possible whatever mode the editor is in.
    const bool editorOwnsLeft = panel_ != nullptr && panel_->editor.wantsMouse();
    const bool inInspect = store_ != nullptr && store_->workspace.current == ui::shell::WorkspaceId::Inspect;

    switch (event.type) {
    case SDL_EVENT_MOUSE_BUTTON_DOWN: {
        viewportLastMouse_ = glm::vec2(event.button.x, event.button.y);
        viewportDragTotal_ = glm::vec2(0.0f);
        const SDL_Keymod mods = SDL_GetModState();
        viewportLookStarted_ = false;
        if (inInspect) {
            // ADR-3169. In Inspect only the left button moves the camera: a drag looks around (a right or middle press is
            // nothing to the camera: the right button is the menu's). Cmd alone makes the press a note's (ADR-3373).
            if (event.button.button != SDL_BUTTON_LEFT) {
                break;
            }
            viewportNoteGesture_ = false;
            if ((mods & SDL_KMOD_GUI) != 0 && (mods & (SDL_KMOD_CTRL | SDL_KMOD_SHIFT | SDL_KMOD_ALT)) == 0 &&
                !imgui_->wantsTextInput() && !imgui_->popupOpen()) {
                viewportNoteGesture_ = true;
                if (panel_ != nullptr) {
                    panel_->leftOffEditor = true; // the editor draws no selection box from a note's drag
                }
                break;
            }
            const bool lookable = !editorOwnsLeft && (mods & (SDL_KMOD_SHIFT | SDL_KMOD_ALT)) == 0;
            if (lookable || ((mods & SDL_KMOD_GUI) != 0 && (mods & SDL_KMOD_ALT) == 0 && !editorOwnsLeft)) {
                viewportGesture_ = ViewportGesture::Look;
                if (panel_ != nullptr) {
                    panel_->leftOffEditor = true;
                }
                if (!cameraDirection_.directed && engine_->timeline().isAutomated("camera/position") && panel_ != nullptr) {
                    panel_->setStatus("the timeline is driving the camera -- Camera > Hand Camera Back "
                                      "to the Viewport to move it by hand");
                }
                break;
            }
        }
        // One rule, shared with the editor, decided from the button and the modifiers rather than
        // from who asked first (`ui::viewportIntent`). The left button belongs to the editor unless
        // the camera modifier is held; the other buttons are always the camera's.
        //
        // `editorOwnsLeft` above is still read elsewhere, but it can no longer be the only thing
        // standing between a press and an orbit -- which is what made box selection unreachable,
        // because the editor does not know a press is a drag until the pointer travels and by then
        // the camera had taken the gesture.
        const ui::ViewportIntent intent = ui::viewportIntent(
            event.button.button == SDL_BUTTON_LEFT, event.button.button == SDL_BUTTON_MIDDLE,
            event.button.button == SDL_BUTTON_RIGHT, (mods & SDL_KMOD_ALT) != 0,
            (mods & SDL_KMOD_SHIFT) != 0);
        // A camera gesture that is about to be overruled by automation nobody here owns. Said once
        // per gesture rather than once per frame of it, and said rather than acted on: the tracks
        // belong to whoever wrote them.
        const auto announceAutomation = [this] {
            if (!cameraDirection_.directed && engine_->timeline().isAutomated("camera/position") &&
                panel_ != nullptr) {
                panel_->setStatus("the timeline is driving the camera -- Camera > Hand Camera Back "
                                  "to the Viewport to move it by hand");
            }
        };
        switch (intent) {
        case ui::ViewportIntent::CameraPan:
            viewportGesture_ = ViewportGesture::Pan;
            announceAutomation();
            break;
        case ui::ViewportIntent::CameraLook:
            viewportGesture_ = ViewportGesture::Look;
            announceAutomation();
            break;
        case ui::ViewportIntent::CameraOrbit:
            viewportGesture_ = ViewportGesture::Orbit;
            announceAutomation();
            break;
        case ui::ViewportIntent::EditorPointer:
            // ADR-2898. In Inspect, Cmd + the left button turns the camera in place, as the right button does (a
            // trackpad has no comfortable right-drag). Shift stays selection (click adds, drag draws an additive box).
            // It acts on motion only: a Cmd-click that never travels does what it did before (nothing is bound to it).
            if (event.button.button == SDL_BUTTON_LEFT && (mods & SDL_KMOD_GUI) != 0 && (mods & SDL_KMOD_ALT) == 0 &&
                !editorOwnsLeft && store_ != nullptr && store_->workspace.current == ui::shell::WorkspaceId::Inspect) {
                viewportGesture_ = ViewportGesture::Look;
                announceAutomation();
            }
            break;
        case ui::ViewportIntent::None:
            break; // the editor's, or nothing's
        }
        break;
    }
    case SDL_EVENT_MOUSE_MOTION: {
        if (viewportGesture_ == ViewportGesture::None) {
            break;
        }
        const glm::vec2 now(event.motion.x, event.motion.y);
        const glm::vec2 delta = now - viewportLastMouse_;
        viewportLastMouse_ = now;
        viewportDragTotal_ += glm::abs(delta);
        if (inInspect && panel_ != nullptr && panel_->leftOffEditor && !viewportLookStarted_) {
            // A left press is a click until it has travelled a few points (so a selecting click never turns the view).
            if (viewportDragTotal_.x + viewportDragTotal_.y <= kViewportDragThreshold) {
                break;
            }
            viewportLookStarted_ = true;
        }
        // §22 / ADR-182. `Interaction::CameraOrbit` was declared, named and never begun, so flying
        // the camera in the canvas -- the interaction a person spends most of their time in, and
        // the one §22 asks to be profiled separately from the panels -- was invisible to the
        // latency log. Opened per motion event rather than per gesture: the camera is re-derived
        // and the world re-rendered on each one, so a record per gesture would report the length
        // of the drag rather than what answering it costs. Pan, look and orbit share the kind --
        // they differ in the arithmetic of `applyDrag` and in nothing the frame downstream can
        // tell apart, and three kinds that cost the same thing are three thinner samples.
        // Coalesced the way `TimelineDrag` is: several motion events can land in one frame, and a
        // fresh `begin` while one is open *discards* the older record rather than completing it --
        // measured, when this was a bare begin: 142 begun, 3 completed, **139 abandoned**. Folding
        // into the open record keeps T0 at the batch's oldest input, which is the pessimistic end
        // and the one a latency figure has to be quoted from.
        if (core::interactions().openKind() == core::Interaction::CameraOrbit) {
            core::interactions().noteSuperseded();
        } else {
            core::interactions().beginFromInput(core::Interaction::CameraOrbit);
            core::interactions().markCommand();
        }
        viewportGlide_.cancel();
        ensureFreeCamera();
        setViewportPose(applyDrag(viewportPose(), viewportGesture_, delta, ViewportControlSettings{},
                                  engine_->scene().camera.up));
        break;
    }
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        const bool wasLeft = event.button.button == SDL_BUTTON_LEFT;
        const bool moved = viewportDragTotal_.x + viewportDragTotal_.y > kViewportDragThreshold;
        const SDL_Keymod mods = SDL_GetModState();
        // A left button that went down and up without travelling is a click, not a tiny orbit.
        // Shift no longer disqualifies it: shift-click is how a selection is added to, and it only
        // means "pan" while the button is being *dragged*.
        if (wasLeft && !moved && !editorOwnsLeft && !viewportNoteGesture_ && !(panel_ != nullptr && panel_->editor.cleanView && store_ != nullptr &&
                                                  store_->workspace.current == ui::shell::WorkspaceId::Inspect)) {
            const ui::CanvasPixel pixel = ui::canvasPixelFor(canvas_, event.button.x, event.button.y,
                                                             scale(), renderWidth_, renderHeight_);
            viewportPickPixel_ = glm::uvec2(pixel.x, pixel.y);
            viewportPickPending_ = true;
            viewportPickAdditive_ = (mods & SDL_KMOD_SHIFT) != 0;
            viewportPickInsideGroup_ = (mods & SDL_KMOD_ALT) != 0;
        }
        viewportGesture_ = ViewportGesture::None;
        viewportLookStarted_ = false;
        if (wasLeft) {
            viewportNoteGesture_ = false;
            if (panel_ != nullptr) {
                panel_->leftOffEditor = false;
            }
        }
        break;
    }
    case SDL_EVENT_MOUSE_WHEEL: {
        viewportGlide_.cancel();
        ensureFreeCamera();
        setViewportPose(applyDolly(viewportPose(), event.wheel.y, ViewportControlSettings{}));
        break;
    }
    default:
        break;
    }
}


// ---- Inspect's own movement (ADR-2750) ---------------------------------------------------------------------------

bool Application::viewportKeysLive() const {
    return store_ != nullptr && store_->workspace.current == ui::shell::WorkspaceId::Inspect && canvas_.valid() &&
           (canvas_.hovered || canvas_.focused);
}

float Application::sceneRadius() const {
    if (engine_ == nullptr || engine_->composition() == nullptr) {
        return 10.0f;
    }
    scene::Composition& comp = *engine_->composition();
    std::vector<std::string> roots;
    for (const auto& n : comp.nodes()) {
        if (n && n->parent.empty()) {
            roots.push_back(n->name);
        }
    }
    const scene::WorldBounds bounds = ui::selectionBounds(comp, roots);
    return bounds.valid ? std::max(bounds.radius(), 1.0f) : 10.0f;
}

// The fly keys: W/S forward and back, A/D left and right, E up, Q down. Held keys are read once a frame by
// `serviceViewportMotion`. A key goes to the camera only while the viewport is hovered or focused in Inspect and no text
// field, widget or popup has the keyboard. The arrows are not fly keys: they nudge the selection (below) or, with nothing
// selected, keep their own jobs (lists, the transport).
bool Application::flyKeyEvent(const SDL_Event& event) {
    if (event.type != SDL_EVENT_KEY_DOWN && event.type != SDL_EVENT_KEY_UP) {
        return false;
    }
    if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_ESCAPE && !event.key.repeat && store_ != nullptr &&
        store_->workspace.current == ui::shell::WorkspaceId::Inspect && viewportView_.mode == scene::ViewportCamera::Through &&
        !imgui_->wantsTextInput() && !imgui_->itemActive() && !imgui_->popupOpen()) {
        // Escape leaves "look through a camera": the free viewpoint starts from where the camera is.
        setViewportPose(viewportPose());
        return true;
    }
    if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_H && !event.key.repeat && panel_ != nullptr &&
        (SDL_GetModState() & (SDL_KMOD_GUI | SDL_KMOD_CTRL | SDL_KMOD_ALT)) == 0 && !imgui_->wantsTextInput() &&
        !imgui_->itemActive() && !imgui_->popupOpen() && viewportKeysLive()) {
        panel_->editor.cleanView = !panel_->editor.cleanView; // H: the clean view
        return true;
    }
    std::uint8_t bit = 0;
    switch (event.key.key) {
    case SDLK_W: bit = kFlyForward; break;
    case SDLK_S: bit = kFlyBack; break;
    case SDLK_A: bit = kFlyLeft; break;
    case SDLK_D: bit = kFlyRight; break;
    case SDLK_E: bit = kFlyUp; break;
    case SDLK_Q: bit = kFlyDown; break;
    default: return false;
    }
    if (event.type == SDL_EVENT_KEY_UP) {
        const bool held = (flyKeys_ & bit) != 0;
        flyKeys_ = static_cast<std::uint8_t>(flyKeys_ & ~bit);
        static_cast<void>(held);
        return false; // the release is always shown to ImGui as well, so it never sees a key stuck down
    }
    const SDL_Keymod mods = SDL_GetModState();
    if ((mods & (SDL_KMOD_GUI | SDL_KMOD_CTRL)) != 0 || imgui_->wantsTextInput() || imgui_->itemActive() ||
        imgui_->popupOpen() || !viewportKeysLive()) {
        return false;
    }
    flyKeys_ = static_cast<std::uint8_t>(flyKeys_ | bit);
    viewportGlide_.cancel();
    return true;
}

void Application::glideViewportTo(const CameraPose& pose) {
    ensureFreeCamera();
    viewportGlide_.start(viewportPose(), pose, 0.45f);
}

void Application::serviceViewportMotion() {
    const auto now = std::chrono::steady_clock::now();
    const float dt = lastMotionTick_.time_since_epoch().count() == 0
                         ? 0.0f
                         : std::min(std::chrono::duration<float>(now - lastMotionTick_).count(), 0.1f);
    lastMotionTick_ = now;
    if (engine_ == nullptr) {
        return;
    }
    if (showInProgress()) {
        flyKeys_ = 0;
        viewportGlide_.cancel();
        return;
    }
    if (flyKeys_ != 0 && !viewportKeysLive()) {
        flyKeys_ = 0; // the pointer left, or the workspace changed, with a key held
    }
    if (flyKeys_ != 0) {
        if (flySpeed_ <= 0.0f) {
            flySpeed_ = defaultFlySpeed(sceneRadius());
        }
        const SDL_Keymod mods = SDL_GetModState();
        ensureFreeCamera();
        setViewportPose(applyFly(viewportPose(), flyKeys_, flySpeed_, dt, (mods & SDL_KMOD_SHIFT) != 0,
                                 (mods & SDL_KMOD_ALT) != 0, FlySettings{}, engine_->scene().camera.up));
        return;
    }
    if (viewportGlide_.active) {
        setViewportPose(viewportGlide_.advance(dt));
    }
}

std::optional<std::array<double, 2>> Application::sceneProject(const std::array<double, 3>& world) const {
    if (engine_ == nullptr || renderHeight_ == 0) {
        return std::nullopt;
    }
    const scene::Camera& cam = engine_->scene().camera;
    const float aspect = static_cast<float>(renderWidth_) / static_cast<float>(renderHeight_);
    const glm::vec4 clip = cam.projection(aspect) * cam.view() *
                           glm::vec4(static_cast<float>(world[0]), static_cast<float>(world[1]), static_cast<float>(world[2]), 1.0f);
    if (clip.w <= 1e-4f) {
        return std::nullopt;
    }
    const float x = clip.x / clip.w;
    const float y = clip.y / clip.w;
    if (std::abs(x) > 1.0f || std::abs(y) > 1.0f) {
        return std::nullopt;
    }
    return std::array<double, 2>{static_cast<double>(x * 0.5f + 0.5f), static_cast<double>(0.5f - y * 0.5f)};
}

std::optional<ui::workspace::SceneHit> Application::sceneHitAt(double u, double v) {
    if (engine_ == nullptr || engine_->composition() == nullptr || renderHeight_ == 0) {
        return std::nullopt;
    }
    const scene::Camera& cam = engine_->scene().camera;
    const float aspect = static_cast<float>(renderWidth_) / static_cast<float>(renderHeight_);
    const glm::mat4 inv = glm::inverse(cam.projection(aspect) * cam.view());
    const float nx = static_cast<float>(u) * 2.0f - 1.0f;
    const float ny = 1.0f - static_cast<float>(v) * 2.0f;
    const auto unproject = [&](float z) {
        const glm::vec4 p = inv * glm::vec4(nx, ny, z, 1.0f);
        return glm::vec3(p) / p.w;
    };
    const glm::vec3 origin = unproject(0.0f);
    const glm::vec3 dir = glm::normalize(unproject(1.0f) - origin);
    scene::Composition& comp = *engine_->composition();
    const float world = sceneRadius();
    ui::workspace::SceneHit hit;
    float bestRadius = 0.0f;
    bool found = false;
    for (const auto& n : comp.nodes()) {
        if (!n) {
            continue;
        }
        const scene::WorldBounds b = comp.nodeBounds(n->name);
        if (!b.valid) {
            continue;
        }
        const float r = b.radius();
        if (r <= 0.0f || r > world * 0.6f) {
            continue; // the ground and the sky's stand-ins are under every point
        }
        const std::optional<float> entry = raySphereEntry(origin, dir, b.centre(), r);
        if (!entry) {
            continue;
        }
        if (!found || r < bestRadius) {
            const glm::vec3 p = origin + dir * *entry;
            hit.world = {p.x, p.y, p.z};
            hit.node = n->name;
            bestRadius = r;
            found = true;
        }
    }
    if (!found) {
        // Nothing under the point: the place on that line the viewpoint is looking at.
        const CameraPose pose = viewportPose();
        const float dist = std::clamp(glm::length(pose.target - pose.eye), 1.0f, 200.0f);
        const glm::vec3 p = origin + dir * dist;
        hit.world = {p.x, p.y, p.z};
    }
    return hit;
}

namespace {
// The node's own front (its rotation's +Z, as glTF faces), or null when it is not turned (nothing says which way it faces).
const glm::vec3* objectFront(scene::Composition& comp, const std::string& name, glm::vec3& storage) {
    for (const auto& n : comp.nodes()) {
        if (n && n->name == name) {
            const glm::quat q = comp.nodeWorldTransform(*n).rotation;
            if (std::abs(glm::dot(q, glm::quat(1.0f, 0.0f, 0.0f, 0.0f))) > 0.9999f) {
                return nullptr;
            }
            storage = q * glm::vec3(0.0f, 0.0f, 1.0f);
            return &storage;
        }
    }
    return nullptr;
}
} // namespace

void Application::frameScenePlace(const std::array<double, 3>& world, const std::string& node) {
    if (engine_ == nullptr || engine_->composition() == nullptr) {
        return;
    }
    glm::vec3 centre(static_cast<float>(world[0]), static_cast<float>(world[1]), static_cast<float>(world[2]));
    float radius = 1.0f;
    float baseY = centre.y - 1.0f;
    glm::vec3 front(0.0f);
    const glm::vec3* frontPtr = nullptr;
    if (!node.empty()) {
        const scene::WorldBounds b = engine_->composition()->nodeBounds(node);
        if (b.valid) {
            centre = b.centre();
            radius = b.radius();
            baseY = b.min.y;
            frontPtr = objectFront(*engine_->composition(), node, front);
        }
    } else {
        radius = 1.0f;
    }
    glideViewportTo(frameObject(viewportPose(), centre, std::max(radius, 0.5f), engine_->scene().camera.effectiveFovY(),
                                baseY, frontPtr, engine_->scene().camera.up));
}

void Application::frameSelectionNow(bool all) {
    if (engine_ == nullptr || panel_ == nullptr || engine_->composition() == nullptr) {
        return;
    }
    scene::Composition& comp = *engine_->composition();
    scene::WorldBounds bounds;
    if (all) {
        std::vector<std::string> roots;
        for (const auto& n : comp.nodes()) {
            if (n && n->parent.empty()) {
                roots.push_back(n->name);
            }
        }
        bounds = ui::selectionBounds(comp, roots);
    } else {
        bounds = ui::selectionBounds(comp, panel_->editor.selection.nodes());
        ui::includeSelectedPoints(bounds, comp, panel_->editor.selection.refs());
    }
    if (!bounds.valid) {
        return;
    }
    if (all) {
        glideViewportTo(frameSphere(viewportPose(), bounds.centre(), std::max(bounds.radius(), 0.5f),
                                    engine_->scene().camera.effectiveFovY()));
    } else {
        glm::vec3 front(0.0f);
        const auto& nodes = panel_->editor.selection.nodes();
        const glm::vec3* frontPtr = nodes.size() == 1 && panel_->editor.selection.refs().size() == 1
                                        ? objectFront(comp, nodes.front(), front)
                                        : nullptr;
        glideViewportTo(frameObject(viewportPose(), bounds.centre(), std::max(bounds.radius(), 0.5f),
                                    engine_->scene().camera.effectiveFovY(), bounds.min.y, frontPtr,
                                    engine_->scene().camera.up));
    }
    log::info("viewport: framing {}", all ? "everything" : "the selection");
}


// Viewport probes. Real SDL events, pushed through SDL's own queue, at points expressed as
// fractions of the canvas:
//
//   AVGEN_VIEWPORT_PROBE=<u>,<v>                one left click
//   AVGEN_VIEWPORT_DRAG=<u0>,<v0>,<u1>,<v1>     one left drag; the end may be outside the canvas
//
// Nothing about the path is bypassed: the events are routed by Window::pumpEvents, seen by ImGui,
// gated by the canvas's hover state, converted by canvasPixelFor and answered by the real picker.
// They exist because an editor's interaction cannot be checked by reading it, and a machine that
// is not allowed to post synthetic input to the window server cannot check it by hand either.
//
// Two invariants they are good for:
//   - A click at the canvas centre travels along the camera's forward axis whatever shape the
//     canvas is, so the same probe under two panel widths must report the same world position. It
//     does not if the canvas origin is not subtracted from the click.
//   - A drag that ends outside the canvas must keep moving the camera after it leaves, or a panel
//     has stolen a gesture halfway through (ADR-068).
// One raw SDL event on its way to ImGui, the viewport and the shortcut table. A member rather
// than a lambda in the loop because the loop now pumps the queue twice: once before the
// swapchain wait for window-level events, and once after it so the frame is built on the
// freshest input there is. See runLive().
namespace {

// Where an event happened, when it happened anywhere. Wheel events carry no position of their own,
// so they fall back to the pointer's current place rather than to the origin -- which is inside the
// canvas on most layouts and would have routed every scroll to the world.
[[nodiscard]] bool eventPointer(const SDL_Event& event, float& x, float& y) {
    switch (event.type) {
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        x = event.button.x;
        y = event.button.y;
        return true;
    case SDL_EVENT_MOUSE_MOTION:
        x = event.motion.x;
        y = event.motion.y;
        return true;
    case SDL_EVENT_MOUSE_WHEEL:
        // The wheel event carries the pointer position it happened at (an injected event's, in the E2E suite).
        x = event.wheel.mouse_x;
        y = event.wheel.mouse_y;
        return true;
    default:
        return false; // keys and everything else: not a pointer event, so not the canvas's to claim
    }
}

} // namespace

void Application::handleInputEvent(const SDL_Event& event) {
            // ADR-2691: while the E2E suite runs, the physical mouse and keyboard do not reach Studio (the owner may be
            // using the machine); only the suite's own events, fed through here, do.
            if (e2e_ != nullptr && !e2e_->injecting() &&
                (event.type == SDL_EVENT_MOUSE_MOTION || event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                 event.type == SDL_EVENT_MOUSE_BUTTON_UP || event.type == SDL_EVENT_MOUSE_WHEEL ||
                 event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP ||
                 event.type == SDL_EVENT_TEXT_INPUT || event.type == SDL_EVENT_TEXT_EDITING)) {
                return;
            }
            if (uiSelfTestEvents_) {
                uiEventTypes_[event.type] += 1;
            }
            // TEMPORARY (ui-responsiveness phase 2): every event, not only the motions, and the
            // oldest as well as the newest. A timeline click is a BUTTON_DOWN, so the existing
            // `input->present ms` -- motion only -- cannot see the interaction this phase is about.
            ++probe2::frame().inputEvents;
            std::uint64_t eventNs = 0;
            if (event.type == SDL_EVENT_MOUSE_MOTION) {
                eventNs = event.motion.timestamp;
                ++probe2::frame().pointerEvents;
            } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                       event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
                eventNs = event.button.timestamp;
                ++probe2::frame().pointerEvents;
            } else {
                eventNs = event.common.timestamp;
            }
            probe2::frame().note(eventNs);
            // T0 and T1 for the interaction log. SDL stamps events on its own `SDL_GetTicksNS`
            // clock and every stage downstream is on `steady_clock`; rather than carry two
            // timebases, the event's *age* is measured in SDL's clock and subtracted from the
            // handler's own `steady_clock` reading. The two clocks need only agree on durations,
            // which they do, and not on epochs, which they do not.
            if (eventNs != 0) {
                const core::Stamp receipt = core::Clock::now();
                const std::uint64_t nowNs = SDL_GetTicksNS();
                const std::uint64_t ageNs = nowNs > eventNs ? nowNs - eventNs : 0;
                core::interactions().noteInput(
                    receipt - std::chrono::duration_cast<core::Clock::duration>(
                                  std::chrono::nanoseconds(ageNs)),
                    receipt);
            }
            // Dear ImGui forgets these when a frame ends, before autosave and the clean-up look (handsNow): a scroll, and
            // text that comes without a key (dictation).
            if (event.type == SDL_EVENT_MOUSE_WHEEL || event.type == SDL_EVENT_TEXT_INPUT || event.type == SDL_EVENT_TEXT_EDITING) {
                lastInputSeconds_ = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
            }
            if (event.type == SDL_EVENT_MOUSE_MOTION) {
                ++uiMotionEvents_;
                newestInputNs_ = std::max(newestInputNs_, event.motion.timestamp);
            } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
                ++uiButtonEvents_;
            } else if (event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
                ++uiButtonEvents_;
            }
            // Output windows share the SDL queue; only the main window's input reaches ImGui.
            if (SDL_Window* from = SDL_GetWindowFromEvent(&event); from != nullptr && from != window_->handle()) {
                // ADR-3343: except the show's own keys. A projection on this screen takes the keyboard when it opens.
                if ((event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) && showInProgress()) {
                    switch (event.key.key) {
                    case SDLK_PAGEUP: case SDLK_PAGEDOWN: case SDLK_L: case SDLK_R: case SDLK_LGUI: case SDLK_RGUI:
                    case SDLK_LCTRL: case SDLK_RCTRL: case SDLK_LSHIFT: case SDLK_RSHIFT: {
                        SDL_Event here = event;
                        here.key.windowID = window_->id();
                        handleInputEvent(here);
                        return;
                    }
                    default: break;
                    }
                }
                ++uiFilteredEvents_;
                return;
            }
            // While a take plays, Escape or Space stops it and no other key does anything; the pointer is for Stop.
            if (watching_ != nullptr &&
                (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP ||
                 event.type == SDL_EVENT_MOUSE_MOTION || event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                 event.type == SDL_EVENT_MOUSE_BUTTON_UP || event.type == SDL_EVENT_MOUSE_WHEEL)) {
                if (event.type == SDL_EVENT_KEY_DOWN && (event.key.key == SDLK_ESCAPE || event.key.key == SDLK_SPACE)) {
                    stopTakePlayback();
                } else if (event.type != SDL_EVENT_KEY_DOWN) {
                    imgui_->processEvent(event);
                }
                return;
            }
            // The transport's arrow keys never reach Dear ImGui (ADR-357 gave them the playhead;
            // `NavEnableKeyboard` gives the same keys the focus ring). Deciding here rather than
            // after `handleTransportShortcut` is the whole point: forwarding first and consuming
            // second is what let the playhead step *and* the focus ring walk the transport's own
            // buttons on one press. `ui::transportOwnsArrowKey` carries the reasoning and the three
            // cases where ImGui keeps them.
            //
            // KEY_DOWN only, and KEY_UP always forwarded. If ImGui saw the press -- because a text
            // field had focus at the time -- and the field then deactivated mid-press, swallowing
            // the release would leave ImGui believing the key is still held, and nav would repeat
            // forever. A release for a press it never saw is harmless; the reverse is a stuck key.
            if (!(store_ != nullptr && store_->workspace.current == ui::shell::WorkspaceId::Perform) &&
                flyKeyEvent(event)) {
                return;
            }
            // ADR-2730: with a clip playing in Create's result viewer, Space and the arrows are the clip's (play and
            // pause, a frame back and forward); the editor's transport leaves them, and the arrows reach ImGui.
            const bool clipOwnsKeys = create_ != nullptr && store_ != nullptr &&
                                      store_->workspace.current == ui::shell::WorkspaceId::Create &&
                                      create_->viewer().clipKeys();
            const bool arrowForTransport =
                event.type == SDL_EVENT_KEY_DOWN && !clipOwnsKeys &&
                ui::transportOwnsArrowKey(event.key.key == SDLK_LEFT || event.key.key == SDLK_RIGHT ||
                                              event.key.key == SDLK_UP || event.key.key == SDLK_DOWN,
                                          (SDL_GetModState() & (SDL_KMOD_GUI | SDL_KMOD_CTRL)) != 0,
                                          imgui_->wantsTextInput(), imgui_->itemActive(),
                                          imgui_->popupOpen());
            if (!arrowForTransport) {
                imgui_->processEvent(event);
            }
            // The viewport gets the mouse when the pointer is over the canvas. Since the canvas is
            // an ImGui window of its own (ADR-076), ImGui's WantCaptureMouse is true whenever the
            // pointer is on the world, so it can no longer be the test -- the canvas's own hover
            // state is, and it is false when a panel, a popup or a menu is over it.
            //
            // A drag that began on the canvas keeps the mouse until the button is released:
            // letting a panel steal a gesture halfway through because the cursor passed over it is
            // how an orbit ends up jumping to a stop mid-swing.
            // `canvas_.hovered` is last frame's answer and can be stale by a whole frame -- see
            // `ui::viewportOwnsPointer`, which explains why that let a click on the sequencer
            // select something in the world, and why the pointer's actual position settles it.
            float pointerX = 0.0f;
            float pointerY = 0.0f;
            const bool positional = eventPointer(event, pointerX, pointerY);
            const bool inside = !positional || canvas_.contains(pointerX, pointerY);
            // ADR-2416 (F-3): in Perform nothing reaches the editor: no tool keys, no picks, no transport keys. The
            // registry's live-safe chords (below) are the only shortcuts, and Escape is bound to nothing.
            const bool inPerform = store_ != nullptr && store_->workspace.current == ui::shell::WorkspaceId::Perform;
            if (!inPerform && ui::viewportOwnsPointer(canvas_.hovered, inside,
                                                      viewportGesture_ != ViewportGesture::None ||
                                                          viewportNoteGesture_)) {
                handleViewportEvent(event);
            }
            // Not `wantsKeyboard`. With `NavEnableKeyboard` set, Dear ImGui reports that it wants
            // the keyboard whenever a window has nav focus, and in a docked UI where the canvas is
            // itself a window that is always -- so this guard silently disabled every editor
            // shortcut in the application. The Edit menu is what made it visible: the menu item
            // worked and Cmd+Z did not.
            //
            // The question is whether the user is *typing*, which is what must not be interrupted.
            // ADR-2294: the registry's chords first (the file commands, undo and the edit actions, the workspaces,
            // Go to Anything). Modified chords are the registry's; the viewport's tool keys and the transport's keys
            // are still handled below. Not while typing, as before.
            // Save and Save As also work while typing: they never edit the text, and a person expects Cmd+S to save
            // from the message box as from anywhere else. Every other chord stays the field's while it has the keyboard.
            const bool typing = imgui_->wantsTextInput() || imgui_->itemActive();
            const auto saveChord = [](const std::optional<ui::shell::KeyChord>& c) {
                return c && (c->label() == "Cmd+S" || c->label() == "Cmd+Shift+S");
            };
            if (event.type == SDL_EVENT_KEY_DOWN && store_ != nullptr &&
                (!typing || saveChord(ui::shell::chordFromSdl(event.key.key, event.key.mod)))) {
                const auto chord = ui::shell::chordFromSdl(event.key.key, event.key.mod);
                // ADR-2665: with text selected in a reply, Cmd+C and Cmd+A are the text's (the flow reads them from
                // ImGui), not Edit > Copy / Select All on the scene.
                const bool flowKeys = chord && ui::kit::textFlowHasSelection() &&
                                      (chord->mods & ui::shell::kModCmd) != 0 && (chord->key == "C" || chord->key == "A");
                if (chord && !flowKeys) {
                    ui::shell::FocusState focus;
                    focus.viewportFocused = canvas_.hovered;
                    ui::shell::ShellHost host = shellHost();
                    if (shell_.dispatch(host, *chord, focus)) {
                        return;
                    }
                }
            }
            // ADR-2425 (F-6): Page Up and Page Down are the set list's, and the only keys Perform lets through.
            if (inPerform && event.type == SDL_EVENT_KEY_DOWN && !imgui_->wantsTextInput() && !imgui_->itemActive() &&
                (event.key.key == SDLK_PAGEUP || event.key.key == SDLK_PAGEDOWN) && handleEditorShortcut(event)) {
                return;
            }
            if (inPerform && (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) &&
                !imgui_->wantsTextInput() && !imgui_->itemActive()) {
                return;
            }
            // ADR-2650: over Create's result viewer, Delete, Backspace and F are the notes' and the viewer's (remove the
            // selected note, fit); the world editor must not also delete or frame the selected node.
            const bool viewerKeys = create_ != nullptr && store_ != nullptr &&
                                    store_->workspace.current == ui::shell::WorkspaceId::Create &&
                                    (create_->viewer().hovered() || create_->viewer().clipKeys());
            if (event.type == SDL_EVENT_KEY_DOWN && !imgui_->wantsTextInput() && !viewerKeys &&
                !imgui_->itemActive() && handleEditorShortcut(event)) {
                return;
            }
            // The transport's keys are allowed to repeat -- holding an arrow walks the piece frame
            // by frame, which is the gesture frame stepping exists for -- so they are tested before
            // the non-repeat block below rather than inside it.
            if (event.type == SDL_EVENT_KEY_DOWN && !imgui_->wantsTextInput() && !imgui_->itemActive() &&
                (store_ == nullptr || ui::workspaceGivesKeyToTransport(
                                          store_->workspace.current, event.key.key == SDLK_SPACE,
                                          event.key.key == SDLK_LEFT || event.key.key == SDLK_RIGHT, clipOwnsKeys)) &&
                handleTransportShortcut(event)) {
                return;
            }
}

// The transport's keyboard (ADR-102, and ADR-357 for the arrows). The set every editing tool uses:
// space plays, the arrows step the playhead, home and end go to the ends of the piece.
//
// **The arrows step by whatever the sequencer is snapped to, and Shift is the next unit up.** They
// used to step a frame plain and a beat with Shift, fixed, whatever grid the strip was on -- so a
// person working in beats got frames from the key they were pressing most and a person working in
// frames got beats from the other one. `ui::arrowNudge` holds the table; this reads it.
//
// Global rather than scoped to a focused Sequence panel, deliberately. The arrows already moved the
// playhead from anywhere and the playhead is one object; scoping the *distance* to which window had
// focus would make the same key travel different amounts depending on where you last clicked, and a
// second handler on the panel would have to fight this one for the event or move the playhead twice.
// What is panel-scoped is the *setting* it reads, which is where the setting lives anyway.
//
// Arrows reach here only when the world editor declined them, which it does when nothing is
// selected -- with a selection they nudge it, and that is the older and more specific meaning.
//
// Deliberately not J/K/L. The three-key shuttle is a video-editing convention and `L` is worth more
// here as the loop toggle, which this application has and a shuttle it does not.
bool Application::handleTransportShortcut(const SDL_Event& event) {
    if (engine_ == nullptr) {
        return false;
    }
    const SDL_Keymod mods = SDL_GetModState();
    const bool shift = (mods & SDL_KMOD_SHIFT) != 0;
    const bool command = (mods & (SDL_KMOD_GUI | SDL_KMOD_CTRL)) != 0;
    if (command) {
        return false; // Cmd+arrow and Cmd+L belong to whoever wants them; the transport takes neither
    }
    app::Transport& transport = engine_->transport();
    switch (event.key.key) {
    case SDLK_SPACE:
        if (!event.key.repeat) {
            engine_->togglePlay();
        }
        return true;
    case SDLK_RETURN:
        // Return, not Home: this is the key a person's hand is already on, and Home on a laptop
        // keyboard is a chord. Safe because the transport's keys are only tested when no text field
        // and no widget has the keyboard, so Return still commits what you were typing.
        engine_->seekSeconds(transport.playStartSeconds());
        return true;
    case SDLK_END:
        engine_->seekSeconds(transport.playEndSeconds());
        return true;
    case SDLK_LEFT:
        nudgePlayhead(-1, shift);
        return true;
    case SDLK_RIGHT:
        nudgePlayhead(1, shift);
        return true;
    case SDLK_UP:
        // Up and Down stay marker jumps at every snap mode. They are the "go to the next place" keys
        // and always were; folding them into the grid would leave the piece with no way to jump
        // between its landmarks whenever somebody was working in frames.
        engine_->stepMarkers(-1);
        return true;
    case SDLK_DOWN:
        engine_->stepMarkers(1);
        return true;
    case SDLK_PAGEUP:
    case SDLK_PAGEDOWN: {
        // ADR-1063/2425: the previous / next set-list entry, while live input runs or a listed project is open.
        const int step = event.key.key == SDLK_PAGEDOWN ? 1 : -1;
        if (const auto request = keyCue(step, setList_.indexOf(engine_->projectPath()),
                                        static_cast<int>(setList_.size()), engine_->liveInputOn())) {
            if (!event.key.repeat) {
                (void)cue(*request);
            }
            return true;
        }
        return false;
    }
    case SDLK_L:
        if (!event.key.repeat) {
            const bool wanted = !transport.loop().enabled;
            transport.setLoopEnabled(wanted);
            if (wanted && !transport.loop().usable() && engine_->durationSeconds() > 0.0) {
                transport.setLoop(app::TransportLoop{true, 0.0, engine_->durationSeconds()});
            }
        }
        return true;
    default:
        return false;
    }
}

// One press of Left or Right (ADR-357). `direction` is -1 or +1; `coarse` is Shift.
//
// The decision is `ui::arrowNudge`'s and the movement is the transport's existing stepping, which is
// the split that makes this testable: walking a beat grid is `Engine::beatBoundary`'s job and it
// already falls back from the analysed beats to the tempo, which no pure function handed a vector of
// beat times could reproduce. So the table lives where a test can read it and the walking stays
// where it works.
void Application::nudgePlayhead(int direction, bool coarse) {
    if (engine_ == nullptr) {
        return;
    }
    // The sequencer's grid, if there is a sequencer. Without one the piece has no strip and no snap
    // setting, and Frames is the honest default: it is what the transport did before any of this.
    const int snapMode = panel_ != nullptr ? panel_->sequence.snapMode()
                                           : static_cast<int>(seq::SnapMode::Frames);
    const double viewSpan = panel_ != nullptr ? panel_->sequence.visibleSpanSeconds() : 0.0;
    // `beatsPerBar` from the engine's meter (ADR-896) rather than a literal 4, so the day
    // time-signature detection lands there is one place to change and this follows it.
    const ui::Nudge nudge =
        ui::arrowNudge(snapMode, direction, coarse, engine_->renderSettings().fps, viewSpan,
                       engine_->meter().beatsPerBar);
    switch (nudge.unit) {
    case ui::NudgeUnit::Frames:
        engine_->stepFrames(nudge.count);
        break;
    case ui::NudgeUnit::Beats:
        engine_->stepBeats(nudge.count);
        break;
    case ui::NudgeUnit::Markers:
        engine_->stepMarkers(nudge.count, nudge.sectionsOnly);
        break;
    case ui::NudgeUnit::Seconds:
        // The only arm that computes a time rather than asking for a step, so it is the only one
        // that has to clamp for itself. `seekSeconds` clamps again through `Transport::seek`; this
        // is here so the arm with no grid is clamped by something a test can reach without an engine.
        engine_->seekSeconds(ui::nudgedTime(engine_->transport().positionSeconds(), nudge.seconds,
                                            engine_->durationSeconds()));
        break;
    }
}

// The editor's keyboard shortcuts (world-authoring-spec §43). The set is the one every 3D tool
// uses -- 1/2/3/4 for the tool, G to group, Cmd+D to duplicate, Cmd+Z to undo -- because an artist
// arrives already knowing it, and a tool that renames the shortcuts everybody has in their hands
// is a tool that has to be learned before it can be used.
//
// Repeat is allowed for the nudge keys and for undo, which are the two anybody holds down.
bool Application::handleEditorShortcut(const SDL_Event& event) {
    if (panel_ == nullptr || engine_ == nullptr) {
        return false;
    }
    ui::WorldEditor& editor = panel_->editor;
    const SDL_Keymod mods = SDL_GetModState();
    const bool command = (mods & (SDL_KMOD_GUI | SDL_KMOD_CTRL)) != 0;
    const bool shift = (mods & SDL_KMOD_SHIFT) != 0;

    // The editing actions go through the application's dispatcher, not to this editor. The menu
    // asks the same `execute`, so a shortcut and a menu item cannot come to mean different things
    // -- which is the point of ADR-101 and the reason this switch stopped naming an editor.
    //
    // A recognised shortcut is consumed whether or not it could act: Cmd+Z with nothing to undo
    // must not fall through and mean something else.
    const auto dispatch = [this](EditAction action) {
        if (edits_.canExecute(action)) {
            static_cast<void>(edits_.execute(action, *engine_));
        }
        return true;
    };

    // ADR-2294: Cmd+Z, Cmd+Shift+Z, Cmd+Y, Cmd+X, Cmd+C, Cmd+V, Cmd+D, Cmd+A and Cmd+Shift+A are Studio commands now
    // (ui/shell/command_table.cpp), dispatched through the registry before this runs and bound to the same
    // `EditSystem::execute`. What stays here is the world editor's own: grouping and the viewport's tool keys.
    // ADR-2365: in Inspect the editor is read-only, and of its keys only F (frame the selection) and Shift-F (frame
    // everything) remain: they move Studio's own viewpoint, never the project.
    if (editor.readOnly) {
        if (command || event.key.repeat || event.key.key != SDLK_F) {
            return false;
        }
        if (shift) {
            frameAllRequested_ = true;
            return true;
        }
        if (editor.selection.empty()) {
            return false;
        }
        panel_->editPanel.frameSelectionRequested = true;
        return true;
    }
    if (command) {
        switch (event.key.key) {
        case SDLK_G:
            // Grouping stays the world editor's: it is not an action other editors have, and
            // inventing a global "group" for one editor is the pile of special cases this replaces.
            if (shift) {
                editor.ungroupSelection(*engine_);
            } else {
                editor.groupSelection(*engine_);
            }
            return true;
        default:
            return false;
        }
    }
    if (event.key.repeat) {
        // Only the nudges repeat below this line.
        switch (event.key.key) {
        case SDLK_UP:
        case SDLK_DOWN:
        case SDLK_LEFT:
        case SDLK_RIGHT:
            break;
        default:
            return false;
        }
    }

    // Arrow keys nudge the selection along the world axes, by the snap grid when one is set and by
    // a tenth of a metre when it is not. Holding shift makes it ten times as far, which is the
    // gesture for "about there" against "exactly there".
    const float step = (editor.snap.move > 0.0f ? editor.snap.move : 0.1f) * (shift ? 10.0f : 1.0f);
    switch (event.key.key) {
    case SDLK_B:
        editor.mode = ui::EditorMode::Place;
        return true;
    // The tools are the digits 1 Select, 2 Move, 3 Rotate, 4 Scale: W/A/S/D/Q/E fly the camera in Inspect. A digit is
    // never a tool while a text field has the keyboard (the caller's guard), and Cmd+digit is the workspaces' (the
    // command branch above).
    case SDLK_1:
        editor.mode = ui::EditorMode::Select;
        return true;
    case SDLK_2:
        editor.gizmoMode = ui::GizmoMode::Move;
        editor.mode = ui::EditorMode::Select;
        return true;
    case SDLK_3:
        // Rotate, unconditionally: the old E fell through to the File menu's "open environment" with nothing selected,
        // and a tool key that sometimes opens a file browser is not a tool key. Opening an environment keeps its File
        // menu item.
        editor.gizmoMode = ui::GizmoMode::Rotate;
        editor.mode = ui::EditorMode::Select;
        return true;
    case SDLK_4:
        editor.gizmoMode = ui::GizmoMode::Scale;
        editor.mode = ui::EditorMode::Select;
        return true;
    case SDLK_X:
        editor.localSpace = !editor.localSpace;
        return true;
    case SDLK_DELETE:
    case SDLK_BACKSPACE:
        // Only ours when there is something to delete. Swallowing the key with an empty selection
        // takes it away from whatever else might want it and gives nothing back -- which is why
        // this one asks availability first, where Cmd+Z is consumed either way: nothing else in
        // this application wants Cmd+Z, and plenty might want Delete.
        if (!edits_.canExecute(EditAction::Delete)) {
            return false;
        }
        return dispatch(EditAction::Delete);
    // The arrows nudge only while the pointer is over the viewport; otherwise they fall through to
    // the transport. See `ui::editorOwnsArrowKey` for why a selection alone is not enough -- making
    // lights selectable would otherwise have stopped the arrows scrubbing across the whole
    // application for as long as a light was selected.
    case SDLK_UP:
    case SDLK_DOWN:
    case SDLK_LEFT:
    case SDLK_RIGHT: {
        if (!ui::editorOwnsArrowKey(!editor.selection.empty(), canvas_.hovered)) {
            return false;
        }
        const auto pressed = event.key.key;
        const glm::vec3 delta = pressed == SDLK_UP     ? glm::vec3(0.0f, 0.0f, -step)
                                : pressed == SDLK_DOWN ? glm::vec3(0.0f, 0.0f, step)
                                : pressed == SDLK_LEFT ? glm::vec3(-step, 0.0f, 0.0f)
                                                       : glm::vec3(step, 0.0f, 0.0f);
        editor.nudgeSelection(*engine_, delta);
        return true;
    }
    case SDLK_F: {
        if (editor.selection.empty()) {
            return false;
        }
        panel_->editPanel.frameSelectionRequested = true;
        return true;
    }
    default:
        return false;
    }
}

void Application::runViewportProbe(int frameIndex) {
    static const char* const clickSpec = std::getenv("AVGEN_VIEWPORT_PROBE");
    static const char* const dragSpec = std::getenv("AVGEN_VIEWPORT_DRAG");
    if ((clickSpec == nullptr && dragSpec == nullptr) || !canvas_.valid() || window_ == nullptr) {
        return;
    }
    const auto pointAt = [this](float u, float v) {
        return glm::vec2(canvas_.x + canvas_.width * u, canvas_.y + canvas_.height * v);
    };
    const auto push = [this](std::uint32_t type, glm::vec2 at) {
        SDL_Event e{};
        e.type = type;
        if (type == SDL_EVENT_MOUSE_MOTION) {
            e.motion.windowID = window_->id();
            e.motion.x = at.x;
            e.motion.y = at.y;
        } else {
            e.button.windowID = window_->id();
            e.button.button = SDL_BUTTON_LEFT;
            e.button.down = type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            e.button.clicks = 1;
            e.button.x = at.x;
            e.button.y = at.y;
        }
        SDL_PushEvent(&e);
    };

    if (clickSpec != nullptr) {
        float u = 0.5f;
        float v = 0.5f;
        if (std::sscanf(clickSpec, "%f,%f", &u, &v) == 2) {
            const glm::vec2 at = pointAt(u, v);
            // The move goes first and early: the canvas's hover state, which is what lets the click
            // reach the scene at all, is settled by ImGui on the frame after the pointer arrives.
            if (frameIndex == 120) {
                log::info("probe: canvas ({:.0f},{:.0f}) {:.0f}x{:.0f} points, render {}x{} px; clicking ({:.1f},{:.1f})",
                          canvas_.x, canvas_.y, canvas_.width, canvas_.height, renderWidth_, renderHeight_, at.x, at.y);
                push(SDL_EVENT_MOUSE_MOTION, at);
            } else if (frameIndex == 150) {
                push(SDL_EVENT_MOUSE_BUTTON_DOWN, at);
            } else if (frameIndex == 152) {
                push(SDL_EVENT_MOUSE_BUTTON_UP, at);
            }
        }
        return;
    }

    float u0 = 0.5f;
    float v0 = 0.5f;
    float u1 = 0.0f;
    float v1 = 0.5f;
    if (std::sscanf(dragSpec, "%f,%f,%f,%f", &u0, &v0, &u1, &v1) != 4) {
        return;
    }
    constexpr int kStart = 120;
    constexpr int kSteps = 16;
    const auto say = [this](const char* what, glm::vec2 at) {
        const CameraPose pose = viewportPose();
        log::info("probe-drag: {} at ({:.1f},{:.1f}) {} canvas; eye ({:.3f}, {:.3f}, {:.3f})", what, at.x, at.y,
                  canvas_.contains(at.x, at.y) ? "inside" : "OUTSIDE", pose.eye.x, pose.eye.y, pose.eye.z);
    };
    if (frameIndex == kStart) {
        push(SDL_EVENT_MOUSE_MOTION, pointAt(u0, v0));
        say("start", pointAt(u0, v0));
    } else if (frameIndex == kStart + 30) {
        push(SDL_EVENT_MOUSE_BUTTON_DOWN, pointAt(u0, v0));
    } else if (frameIndex > kStart + 30 && frameIndex <= kStart + 30 + kSteps * 2 && (frameIndex & 1) == 0) {
        const float t = static_cast<float>(frameIndex - kStart - 30) / static_cast<float>(kSteps * 2);
        const glm::vec2 at = pointAt(u0 + (u1 - u0) * t, v0 + (v1 - v0) * t);
        push(SDL_EVENT_MOUSE_MOTION, at);
        say("moved", at);
    } else if (frameIndex == kStart + 30 + kSteps * 2 + 4) {
        const glm::vec2 at = pointAt(u1, v1);
        push(SDL_EVENT_MOUSE_BUTTON_UP, at);
        say("released", at);
    }
}

std::size_t Application::placeAt(glm::vec3 position, glm::vec3 normal) {
    if (placementAssetId_.empty() || engine_ == nullptr || panel_ == nullptr) {
        return 0;
    }
    const assets::AssetLibrary* library = panel_->worldBuilder.library();
    if (library == nullptr) {
        log::warn("place: no asset library is loaded");
        return 0;
    }
    const assets::AssetDescriptor* asset = library->find(placementAssetId_);
    if (asset == nullptr) {
        log::warn("place: '{}' is not in the library", placementAssetId_);
        return 0;
    }
    const std::string file = library->resolve(*asset).generic_string();
    if (file.empty()) {
        log::warn("place: '{}' has no file", placementAssetId_);
        return 0;
    }

    const auto plan = planPlacements(placement_, position, normal, placementSeed_++);
    // The library's own sizing, applied once. The placement's jitter multiplies it, so a plan can be
    // reasoned about in "how much bigger than usual" without knowing anything about the pack the
    // asset came from.
    const float base = normalisingScale(*asset);

    std::vector<std::string> taken;
    if (const auto* composition = engine_->composition()) {
        for (const auto& node : composition->nodes()) {
            if (node) {
                taken.push_back(node->name);
            }
        }
    }

    std::size_t made = 0;
    for (const Placement& p : plan) {
        scene::CompositionNode node;
        node.name = uniquePlacementName(placementAssetId_, taken);
        taken.push_back(node.name);
        node.kind = scene::NodeKind::Gltf;
        node.asset = file;
        node.transform.position = p.position;
        node.transform.scale = glm::vec3(base * p.scale);
        glm::quat rotation = glm::angleAxis(p.yaw, glm::vec3(0.0f, 1.0f, 0.0f));
        if (placement_.alignToNormal) {
            // Stand along the surface rather than along the world's up. The shortest rotation from
            // up to the normal, then the yaw about that -- applied in this order, or the yaw is
            // about the wrong axis and objects on a slope all face the same way regardless of it.
            const glm::vec3 up(0.0f, 1.0f, 0.0f);
            const glm::vec3 n = glm::normalize(p.normal);
            if (glm::dot(up, n) < 0.9999f) {
                rotation = glm::rotation(up, n) * rotation;
            }
        }
        node.transform.rotation = rotation;
        if (auto added = engine_->addNode(std::move(node)); !added) {
            log::warn("place: {}", added.error().message);
        } else {
            ++made;
        }
    }
    if (made > 0) {
        log::info("place: {} x '{}' ({}) at ({:.2f}, {:.2f}, {:.2f})", made, placementAssetId_,
                  placementModeName(placement_.mode), position.x, position.y, position.z);
    }
    return made;
}

void Application::serviceViewportPick() {
    if (!viewportPickPending_) {
        return;
    }
    if (renderer_ == nullptr || engine_ == nullptr) {
        if (viewportPickForNote_) {
            viewportPickPending_ = false;
            viewportPickForNote_ = false;
            create_->notes().viewportPicked({}, false);
        }
        return;
    }
    viewportPickPending_ = false;

    PickView view;
    // The canvas, not the window: the identifier and depth targets are the size the world was
    // rendered at, and the ray a pixel stands for is built from the same aspect the camera used.
    const std::uint32_t pw = renderWidth_;
    const std::uint32_t ph = renderHeight_;
    if (pw == 0 || ph == 0) {
        return;
    }
    view.size = glm::uvec2(pw, ph);
    const scene::Camera& camera = engine_->scene().camera;
    const float aspect = static_cast<float>(pw) / static_cast<float>(std::max(ph, 1u));
    view.invViewProj = glm::inverse(camera.projection(aspect) * camera.view());
    view.cameraPosition = camera.position;
    view.cameraForward = glm::normalize(camera.target - camera.position);

    // C1: a note's snap. The same id target and the same resolvers as a click, but the answer is a node name for the
    // note: no helper (light, camera) picks, no selection, no generator element.
    if (viewportPickForNote_) {
        viewportPickForNote_ = false;
        std::string node;
        if (auto result = pickAt(*context_, renderer_->identifierTexture(), renderer_->linearDepthTexture(), view,
                                 viewportPickPixel_);
            result && result->hit && engine_->composition() != nullptr) {
            const scene::Composition& comp = *engine_->composition();
            const std::uint32_t index = scene::pickIndexOf(result->objectId);
            const scene::CompositionNode* hitNode = nullptr;
            switch (scene::pickSpaceOf(result->objectId)) {
            case scene::PickSpace::Entity: hitNode = comp.nodeForEntity(index); break;
            case scene::PickSpace::Procedural: hitNode = comp.nodeForProcedural(index); break;
            case scene::PickSpace::Sdf: break;
            }
            if (hitNode != nullptr) {
                node = hitNode->name;
            }
        }
        log::info("notes: the pick at ({}, {}) found {}", viewportPickPixel_.x, viewportPickPixel_.y,
                  node.empty() ? std::string("no node") : "'" + node + "'");
        create_->notes().viewportPicked(node, !node.empty());
        return;
    }

    // Editor helpers first, on the CPU, in screen space -- before the GPU readback and regardless of
    // what geometry is behind them.
    //
    // A light has no geometry, so it is in no identifier target and the readback below can never
    // find one. See `ui::pickProjectedPoint` for why this is screen space rather than a fifth
    // `PickSpace`: the tag has one free value and two claimants, and a helper written into the
    // identifier target would be in a pass the offline renderer runs.
    //
    // Before the readback and not after, because a helper drawn on top of the world should be
    // picked as though it is on top of the world. Clicking the star over a tree selects the light,
    // not the tree; clicking two centimetres away selects the tree.
    if (panel_ != nullptr && engine_->composition() != nullptr) {
        const scene::Composition& comp = *engine_->composition();
        const glm::vec2 ndc(
            (static_cast<float>(viewportPickPixel_.x) / static_cast<float>(std::max(pw, 1u))) * 2.0f - 1.0f,
            1.0f - (static_cast<float>(viewportPickPixel_.y) / static_cast<float>(std::max(ph, 1u))) * 2.0f);
        const int hit = ui::pickLightMarker(comp, camera, aspect, ndc);
        if (hit >= 0) {
            const ui::SelectionRef ref{ui::SelectionRef::Kind::Light,
                                       comp.authoredLights()[static_cast<std::size_t>(hit)].light.name};
            if (viewportPickAdditive_) {
                panel_->editor.selection.toggle(ref);
            } else {
                panel_->editor.selection.set(ref);
            }
            return; // the light took the click
        }

        // Cameras, the same way and after the lights: where a camera body and a light marker
        // overlap the light wins, because a light is the thing a person is usually reaching for
        // while composing and a camera can also be chosen from its own panel.
        std::vector<glm::vec3> cameraPositions;
        std::vector<const scene::CameraRig*> rigs;
        for (const scene::CameraRig& rig : comp.cameraDirection().cameras) {
            cameraPositions.push_back(rig.position);
            rigs.push_back(&rig);
        }
        const int cameraHit =
            ui::pickProjectedPoint(cameraPositions, camera, aspect, ndc, ui::kHelperPickRadius);
        if (cameraHit >= 0) {
            const scene::CameraRig& rig = *rigs[static_cast<std::size_t>(cameraHit)];
            const ui::SelectionRef ref{ui::SelectionRef::Kind::Camera, rig.name};
            if (viewportPickAdditive_) {
                panel_->editor.selection.toggle(ref);
            } else {
                panel_->editor.selection.set(ref);
            }
            return; // the camera took the click
        }
    }

    auto result = pickAt(*context_, renderer_->identifierTexture(), renderer_->linearDepthTexture(),
                         view, viewportPickPixel_);
    if (!result) {
        log::warn("pick: {}", result.error().message);
        return;
    }
    if (!result->hit) {
        // The sky. Deselecting is what a click on nothing means everywhere else, so it means it
        // here too rather than leaving the previous selection stuck -- unless this was a shift
        // click, which is an addition and must not throw away what is already chosen.
        // ADR-2364: the editor clears THE selection; the World panel and Inspect read the same one.
        if (panel_ != nullptr) {
            panel_->editor.applyPick(*engine_, {}, viewportPickAdditive_, viewportPickInsideGroup_);
        }
        return;
    }
    viewportPickPosition_ = result->position;
    const auto* composition = engine_->composition();
    // Which numbering this id belongs to, then the resolver for it. Three renderers write into one
    // object id and each counts from zero, so the tag is the only thing that says what the number
    // counts (scene_types.hpp, `PickSpace`). Resolving every id as an entity index -- which is what
    // this did -- meant a click on anything scattered selected whichever node owned that entity, or
    // nothing: in a scatter world, almost every click.
    const scene::CompositionNode* node = nullptr;
    if (composition != nullptr) {
        const std::uint32_t index = scene::pickIndexOf(result->objectId);
        switch (scene::pickSpaceOf(result->objectId)) {
        case scene::PickSpace::Entity:
            node = composition->nodeForEntity(index);
            break;
        case scene::PickSpace::Procedural:
            node = composition->nodeForProcedural(index);
            break;
        case scene::PickSpace::Sdf:
            break; // no resolver yet; a click on one deselects rather than selecting somebody else
        }
    }
    if (node == nullptr) {
        // Geometry no node owns -- terrain chunks, an SDF, a procedural the composition did not
        // emit. The position is still useful.
        log::info("pick: surface at ({:.2f}, {:.2f}, {:.2f})", result->position.x,
                  result->position.y, result->position.z);
        return;
    }
    // ADR-1117: a click on a generated world resolves to one element through the generator's CPU
    // mirror -- the depth buffer said where the click landed; the mirror says which cell's element is
    // there. No GPU readback of records, and no records to read.
    if (panel_ != nullptr) {
        panel_->world.generatorPick.reset();
        if (scene::pickSpaceOf(result->objectId) == scene::PickSpace::Procedural) {
            const std::uint32_t index = scene::pickIndexOf(result->objectId);
            const auto& procedurals = engine_->scene().procedurals;
            if (index < procedurals.size() && procedurals[index].isGenerator()) {
                const scene::ProceduralGeometry& pg = procedurals[index];
                const glm::vec3 pointGen =
                    glm::vec3(glm::inverse(pg.distributionTransform.matrix()) * glm::vec4(result->position, 1.0f));
                const float radius = scene::sourceBoundingRadius(pg.source, pg.sourceTransform.scale);
                if (auto e = scene::generatorNearest(pg.distribution.generator, pg.variation.seed,
                                                     pg.generatorVariation(), pointGen, radius)) {
                    panel_->world.generatorPick = ui::WorldPanel::GeneratorPick{pg.name, *e};
                    log::info("pick: '{}' element in cell ({}, {})", pg.name, e->ix, e->iz);
                }
            }
        }
    }
    if (panel_ != nullptr) {
        // The editor decides what a click on this node *means* -- whether it selects the node or
        // the group it is in, and whether it replaces the selection or adds to it (ADR-092). It writes
        // THE selection (ADR-2364), which the World panel and Inspect both read.
        panel_->editor.applyPick(*engine_, node->name, viewportPickAdditive_, viewportPickInsideGroup_);
    }
    log::info("pick: '{}' at ({:.2f}, {:.2f}, {:.2f})", node->name, result->position.x,
              result->position.y, result->position.z);
}



Result<void> Application::directCameraFromTrack() {
    if (engine_ == nullptr || engine_->composition() == nullptr) {
        return fail("--direct needs a scene; load a project or generate a world first");
    }
    if (!options_.directorSettings.empty()) {
        if (auto ok = applyDirectorArgs(cameraDirection_.settings, options_.directorSettings); !ok) {
            return std::unexpected(ok.error());
        }
    }
    // ADR-249. Loaded here rather than at start-up because a plan belongs to the piece that is
    // loaded, and `--project` has already run by the time this is called -- so a plan on the command
    // line replaces the project's rather than being replaced by it, which is the way round a person
    // typing one expects.
    //
    // ADR-923: and it is *directed*, not merely stored. `songPlanForEngine` puts the film's own
    // sections first, so for any project with a section timeline -- Glowmere Valley 3's has
    // thirteen -- a plan on the command line was saved and never cut. It is handed to the director
    // explicitly for this run; the project keeps it as its saved plan, under the usual precedence.
    std::optional<SongPlan> commandLinePlan;
    if (options_.songPlan) {
        std::ifstream in(*options_.songPlan);
        if (!in) {
            return fail("--song-plan: cannot open {}", options_.songPlan->string());
        }
        nlohmann::json doc;
        try {
            in >> doc;
        } catch (const std::exception& e) {
            return fail("--song-plan {}: {}", options_.songPlan->string(), e.what());
        }
        auto plan = songPlanFromJson(doc);
        if (!plan) {
            return std::unexpected(plan.error());
        }
        log::info("song plan: {} section(s) from {}", plan->sections.size(),
                  options_.songPlan->string());
        commandLinePlan = *plan;
        engine_->songPlan() = std::move(*plan);
        // Once. This function is also every interactive re-cut (Enable, a section edit), and the
        // plan on the command line was for the run's first cut: afterwards the project holds it as
        // its saved plan and a person's edits to the film's sections take over, as they always do.
        options_.songPlan.reset();
    }
    // The panel's settings, not the defaults (see `directFromHeroes`): the first cut -- the one the Enable button makes --
    // once silently took `AutoDirectorSettings{}`.
    const bool song = cameraDirection_.settings.mode == DirectorMode::Song;
    SongDirection cut;
    std::vector<world::HeroPoint> generatedHeroes;
    if (panel_ != nullptr && panel_->worldBuilder.lastWorld) {
        generatedHeroes = panel_->worldBuilder.lastWorld->composed.plan.heroes;
    }
    auto installed = directFromHeroes(*engine_, cameraDirection_, generatedHeroes,
                                      song && commandLinePlan ? &*commandLinePlan : nullptr, song ? &cut : nullptr);
    if (!installed) {
        return std::unexpected(installed.error());
    }
    if (options_.cutReport) {
        // Refused rather than written empty: a report of a mode that has no cut report would read as
        // a film with no shots.
        if (!song) {
            return fail("--cut-report reports a Song Mode cut; direct with --director mode=song");
        }
        std::ofstream report(*options_.cutReport);
        if (!report) {
            return fail("--cut-report: cannot write {}", options_.cutReport->string());
        }
        report << cut.report().dump(2) << "\n";
        log::info("cut report: {} shot(s) written to {}", cut.decisions.size(), options_.cutReport->string());
    }
    return {};
}

int Application::run() {
    const auto arms = parseUiScript(options_.uiScript);
    const bool demoArm = arms && (has(*arms, UiScriptArm::C2Demo) || has(*arms, UiScriptArm::Journey) ||
                                  has(*arms, UiScriptArm::E2E));
    if (demoArm && options_.aiScript) {
        // ADR-2520: the acceptance demos type their own requests into Create; the script only stands in for the model.
        if (!installScriptedClaude()) {
            return 7;
        }
    } else if (!options_.aiPrompt.empty() || options_.aiScript) {
        if (const int aiCode = runAiTask(); aiCode != 0) {
            return aiCode;
        }
        // ADR-2165: a batch run finishes the render jobs its script started and did not wait for, as `avgen call`
        // does (the editor's frame loop steps them).
        while (options_.headless && host_->hasJobs()) {
            const bool more = host_->stepJobs();
            if (!more) {
                break;
            }
            const api::EngineHostJobStats stats = host_->jobStats();
            if (!stats.running || stats.tracing) {
                // waiting for the GPU lock, or (ADR-2341) a hybrid frame tracing on the CPU
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
    }
    const int code = options_.headless ? runHeadless() : runLive();
    if (options_.saveProject) {
        storeOutputsToProject();
        if (auto r = engine_->saveProject(*options_.saveProject); !r) {
            log::error("save project: {}", r.error().message);
            return code == 0 ? 6 : code;
        }
        log::info("project saved to {}", options_.saveProject->string());
    }
    if (options_.saveScene) {
        if (auto r = engine_->saveComposition(*options_.saveScene); !r) {
            log::error("save scene: {}", r.error().message);
            return code == 0 ? 6 : code;
        }
        log::info("scene saved to {}", options_.saveScene->string());
    }
    return code;
}

int Application::runLive() {
    // ADR-1102: live, an SDF tree variant compiles on Dawn's workers and is drawn interpreted until it exists.
    renderer_->sdfs().setAsyncCompile(!options_.liveProfile.enabled || options_.liveProfile.prewarm);
    renderer_->sdfs().setPrewarm(!options_.liveProfile.enabled || options_.liveProfile.prewarm);
    RealtimeClock clock;
    ui::FrameStats stats;
    stats.adapter = context_->capabilities().adapterName;
    stats.backend = context_->capabilities().backendName;
    double fpsAccum = 0.0;
    int fpsFrames = 0;
    auto fpsStart = std::chrono::steady_clock::now();
    int framesRendered = 0;
    FrameTime lastTime{};
    Rng stressRng(options_.stressSeed);

    // The main thread's frame, phase by phase. Resolved once: `phase()` is a linear scan over the
    // names and is not for the hot path, and a function-local static would be a guarded load per
    // frame for no reason when the loop can simply hold them.
    core::PhaseProfiler& prof = cpuProfile_;
    const int kPhScript = prof.phase("ui.script");
    // The AI control plane's per-frame cost, named so it appears in --profile-cpu like everything
    // else. An idle plane must measure as nothing, and a phase is how that is checked rather than
    // asserted.
    const int kPhAi = prof.phase("ai.pump");
    const int kPhEvents = prof.phase("events.poll");
    const int kPhEngine = prof.phase("engine.update");
    // The interactive seek, out of `ui.build` and into a phase of its own. A cost attributed to the
    // phase that pays it is a cost somebody can budget; one hidden inside the UI build is a cost
    // that gets described as "the UI is slow".
    const int kPhSeekService = prof.phase("seek.service");
    const int kPhUi = prof.phase("ui.build");
    const int kPhAcquire = prof.phase("gpu.acquire WAIT");
    const int kPhDebug = prof.phase("debug.geometry");
    const int kPhRecord = prof.phase("render.record");
    const int kPhImgui = prof.phase("imgui.record");
    const int kPhSubmit = prof.phase("gpu.submit");
    const int kPhPresent = prof.phase("gpu.present WAIT");
    const int kPhPick = prof.phase("viewport.pick");
    const int kPhOutputs = prof.phase("outputs+share");
    const int kPhJob = prof.phase("render.job");
    const int kPhEvProc = prof.phase("gpu.processEvents");
    const int kPhResize = prof.phase("canvas.resize");
    const int kPhLatency = prof.phase("input->present ms");
    const int kPhAllocK = prof.phase("# kallocs/frame");
    const int kPhAllocUi = prof.phase("# allocs ui.build");
    const int kPhAllocEngine = prof.phase("# allocs engine.upd");
    const int kPhAllocRecord = prof.phase("# allocs render.rec");
    const int kPhAllocImgui = prof.phase("# allocs imgui.rec");
    // Structural counters: what the frame *caused*, not how long the machine took to do it. ADR-170
    // is the reason these are here -- a phantom 3.8x regression was nearly filed off timings while
    // the structural counters moved 3.6%, and it was the counters that indicted the machine. A
    // regeneration count cannot be inflated by somebody else's build.
    // TEMPORARY (ui-responsiveness phase 2). These are the phases the investigation added; they
    // are pure measurement and none of them is read by anything that decides what the frame does.
    const int kPhSeek = prof.phase("engine.seek ms");
    const int kPhEntitySeek = prof.phase("  entity re-sim ms");
    const int kPhSeekCount = prof.phase("# seeks/frame");
    const int kPhSimBodies = prof.phase("# resim ksteps");
    const int kPhCatchup = prof.phase("analysis.catchup ms");
    const int kPhUpdControl = prof.phase("upd.control ms");
    const int kPhUpdSignals = prof.phase("upd.signals ms");
    const int kPhUpdMod = prof.phase("upd.modulation ms");
    const int kPhUpdCtrl = prof.phase("upd.controller ms");
    const int kPhUpdOther = prof.phase("upd.other ms");
    const int kPhUiAck = prof.phase("input->ui.build ms");
    const int kPhOldestAck = prof.phase("input oldest->pres");
    const int kPhInputEvents = prof.phase("# input events");
    const int kPhGpuFrame = prof.phase("gpu.frame ms (GPU)");
    // TEMPORARY (ui-responsiveness phase 2): the renderer's own CPU stage breakdown, surfaced into
    // the frame profiler so a `render.record` spike can be attributed to a stage instead of guessed.
    const int kPhRrUploads = prof.phase("rr.uploads ms");
    const int kPhRrProc = prof.phase("rr.procedural ms");
    const int kPhRrObjects = prof.phase("rr.objects ms");
    const int kPhRrFields = prof.phase("rr.fields ms");
    const int kPhRrSdf = prof.phase("rr.sdf ms");
    const int kPhRrLights = prof.phase("rr.lights ms");
    const int kPhMeshUp = prof.phase("mesh upload ms");
    const int kPhTexUp = prof.phase("texture upload ms");
    const int kPhTexCount = prof.phase("# textures uploaded");
    const int kPhEnvMs = prof.phase("environment ms");
    const int kPhMeshCount = prof.phase("# meshes uploaded");
    const int kPhProcGen = prof.phase("# procedural regen");
    const int kPhFlatten = prof.phase("# scene flattens");
    const int kPhEnvBuild = prof.phase("# IBL builds");
    // §15-§17 / §42. Two rows, because "what did it render at" and "how often did it change its
    // mind" are different questions and the second is the one that catches an oscillating
    // controller. `scene Mpx` is the pixel count the scene pass actually shaded, which after the
    // adaptive scale is no longer derivable from the canvas size the run logs at frame 60.
    const int kPhSceneMpx = prof.phase("scene Mpx");
    const int kPhScaleChanges = prof.phase("# live quality changes");
    // ADR-1090: --live-profile --mode live. The loop below is unchanged; each frame is handed to the profile.
    bool liveProfileRunning = false;
    if (options_.liveProfile.enabled) {
        beginLiveProfile();
        liveProfileRunning = true;
    }
    std::uint64_t lastProcGen = scene::proceduralRebuildCount();
    std::uint64_t lastEnvBuild = rendering::environmentBuildCount();
    // Seeded from the composition as it stands *after* the load, so the first frame reports the
    // flattens that frame caused rather than the ones opening the project did.
    std::uint64_t lastFlatten =
        engine_->composition() != nullptr ? engine_->composition()->flattenCount() : 0;
    // The interaction log keeps its own marks rather than sharing the profiler's: the profiler's are
    // advanced inside a block that is skipped when there is no composition, and a counter that
    // silently stops advancing attributes the next real flatten to the wrong interaction.
    std::uint64_t interactionFlattenMark_ = lastFlatten;
    std::uint64_t interactionProcGenMark_ = lastProcGen;
    for (const auto& [kindName, ms] : options_.latencyInject) {
        if (const auto kind = core::interactionFromName(kindName)) {
            core::setInjectedDelay(*kind, ms);
            log::info("latency: injecting {:.1f} ms into every '{}' (ADR-182 control; these "
                      "records are excluded from the distributions)",
                      ms, kindName);
        }
    }
    if (auto arms = parseUiScript(options_.uiScript)) {
        uiScript_ = UiScript(*arms);
        bindGestureArm();
        bindGoLiveArm();
        bindDemoArm(); // ADR-2520
        bindE2eArm();  // ADR-2690
    }
    if (uiScript_.active()) {
        log::info("ui-script: '{}' driving the editor", options_.uiScript);
    }
    installLiveRenderModes(); // ADR-1809
    // ---- the interleaved arms (--ui-ab) ---------------------------------------------------------
    //
    // One process, several interactions, cycled in blocks. The first `uiAbSettle` frames of a block
    // are labelled `kNoGroup` and excluded: an arm must not be charged for the deferral its
    // predecessor left running, nor credited with a pipeline its predecessor already compiled.
    const std::vector<std::string> abArms = splitList(options_.uiAb, ':');
    std::vector<std::string> abEditLog;
    const bool abRunning = !abArms.empty();
    std::vector<int> abGroups;
    if (abRunning) {
        if (abArms.size() > core::PhaseProfiler::kMaxGroups) {
            // Said, not swallowed. A run asked for nine arms and reported eight, and the missing
            // one was the arm the question was about -- a truncation nobody is told about is a
            // measurement of something other than what was asked for.
            log::warn("ui-ab: {} arms asked for, {} is the maximum; the last {} will not run",
                      abArms.size(), core::PhaseProfiler::kMaxGroups,
                      abArms.size() - core::PhaseProfiler::kMaxGroups);
        }
        for (std::size_t a = 0; a < abArms.size() && a < core::PhaseProfiler::kMaxGroups; ++a) {
            prof.nameGroup(static_cast<int>(a), abArms[a]);
            abGroups.push_back(static_cast<int>(a));
        }
        log::info("ui-ab: {} arm(s) x {} block(s) of {} frames ({} settling), interleaved in this process",
                  abGroups.size(), options_.uiAbBlocks, options_.uiAbFrames, options_.uiAbSettle);
    }

    // ADR-1107: the frame cap's grid and the refresh it is aligned to (re-read every couple of seconds:
    // enumerating the displays is not free, and a window dragged to another display is rare).
    double paceDeadlineMs = 0.0;
    double paceRefreshHz = 0.0;
    int paceRefreshAge = 0;
    for (;;) {
        const auto frameStart = std::chrono::steady_clock::now();
        prof.beginFrame();
        static const double slowFrameMs = [] {
            const char* env = std::getenv("AVGEN_SLOW_FRAME_MS");
            return env != nullptr ? std::atof(env) : 0.0;
        }();
        laps_.begin(slowFrameMs > 0.0);
        if (slowFrameMs > 0.0) {
            slowFrameProcessorWait_ = processorWaitMs();
        }
        servicePower();
        // ---- the frame cap (ADR-1107) ----------------------------------------------------------------
        //
        // Wait for the frame's slot on the target's grid, before the input is read, so the wait costs no
        // input latency. The wait is inside the frame interval (it is how long the frame took to come
        // round); the quality controller is fed that interval as before -- see `autoResolution_.note` below.
        // Live editor only (`runHeadless` never gets here), and never while a render job shares the loop
        // or an --ui-ab measurement is running.
        double paceWaitMs = 0.0;
        double pacePeriodMs = 0.0; // the cap's period this frame, 0 = not capped (ADR-1362 reads it)
        {
            const bool capOn = options_.liveFrameCap.value_or(settings_.liveFrameCap) && !host_->jobInLoop() &&
                               !abRunning; // ADR-2165: "a render job shares the loop" is the host's to say
            const bool alignOn = capOn && options_.liveVsyncAlign.value_or(true);
            if (capOn && --paceRefreshAge <= 0) {
                paceRefreshAge = 120;
                int index = window_ != nullptr ? window_->displayIndex() : -1;
                if (projection_.state() == Projection::State::Running) {
                    if (const Output* out = outputs_.find(kProjectionOutputName); out != nullptr && out->desc.display >= 0) {
                        index = out->desc.display;
                    }
                }
                paceRefreshHz = 0.0;
                for (const auto& d : platform::Window::displays()) {
                    if (d.index == index || (index < 0 && d.primary)) {
                        paceRefreshHz = d.refreshRate;
                        // ADR-1609: the vsync of the display the pace is taken from (also read, unaligned, for the
                        // --sonic-live-log's light column).
                        if (index != vsyncDisplayIndex_ || vsyncClock_ == nullptr) {
                            vsyncDisplayIndex_ = index;
                            vsyncClock_ = platform::VsyncClock::forDisplayAt(d.x + d.width / 2, d.y + d.height / 2);
                            liveLead_.reset();
                        }
                    }
                }
            }
            const double period = liveFrameCapPeriodMs(capOn, autoResolution_.settings().targetFps, paceRefreshHz);
            pacePeriodMs = period;
            const double nowMs = std::chrono::duration<double, std::milli>(frameStart.time_since_epoch()).count();
            const LivePaceStep step = livePaceStep(nowMs, paceDeadlineMs, period);
            paceDeadlineMs = step.nextDeadlineMs;
            // ADR-1609: slew the grid's phase so the next frame's GPU end lands just before a vsync.
            lastVsyncShiftMs_ = 0.0;
            if (alignOn && period > 0.0 && vsyncClock_ != nullptr && vsyncClock_->available() && liveLead_.ready()) {
                const double refreshMs = vsyncClock_->periodNs() > 0 ? static_cast<double>(vsyncClock_->periodNs()) / 1e6
                                                                      : (paceRefreshHz > 0.0 ? 1000.0 / paceRefreshHz : 0.0);
                const double vsyncMs =
                    nowMs - static_cast<double>(static_cast<std::int64_t>(sonic::hostNowNs() - vsyncClock_->lastVsyncNs())) / 1e6;
                lastVsyncShiftMs_ = liveVsyncShiftMs(paceDeadlineMs, liveLead_.leadMs() + options_.liveVsyncRoomMs.value_or(presentLimit_.roomMs()), vsyncMs, refreshMs, 0.5);
                paceDeadlineMs += lastVsyncShiftMs_;
            }
            if (step.waitMs > 0.0) {
                std::this_thread::sleep_until(
                    frameStart + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                     std::chrono::duration<double, std::milli>(step.waitMs)));
                paceWaitMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - frameStart)
                                 .count();
            }
        }
        const auto frameWake = std::chrono::steady_clock::now(); // ADR-1609: the lead is measured from here
        renderer_->timeline().setFrame(++liveFrame_);
        laps_.lap("frame cap");
        if (abRunning) {
            const int perBlock = std::max(1, options_.uiAbFrames);
            const auto arms = static_cast<int>(abGroups.size());
            const int index = framesRendered / perBlock;
            const int withinBlock = framesRendered % perBlock;
            if (index >= arms * std::max(1, options_.uiAbBlocks)) {
                break; // every arm has had every block; the report is written on the way out
            }
            const int arm = index % arms;
            if (withinBlock == 0) {
                // Whatever the outgoing arm was holding, it is not holding it now.
                releaseScriptedPointer(*window_);
                const UiAbArm spec = parseUiAbArm(abArms[static_cast<std::size_t>(arm)]);
                // What the outgoing arm proved about itself, before the script that holds it is
                // replaced. Without this the probes an arm prints -- "the box selected 9 of 16",
                // "the handle under the pointer was AxisX" -- die at the first switch, and every
                // `--ui-ab` column would be a frame time with nothing saying the arm did anything
                // at all (ADR-182).
                for (const std::string& line : uiScript_.editLog()) {
                    abEditLog.push_back(line);
                }
                if (auto parsed = parseUiScript(spec.script)) {
                    uiScript_ = UiScript(*parsed);
                    bindGestureArm();
        bindGoLiveArm();
                }
                if (auto* comp = engine_->composition()) {
                    comp->setLegacyProceduralGeneration(spec.legacyProcGen);
                }
                renderer_->setInteractiveEnvironmentBudget(spec.eagerSky ? 0.0 : 2.0);
                renderer_->setLiveSkyLighting(
                    {.enabled = !spec.eagerSky && options_.liveSkyRateHz > 0.0, .maxRateHz = options_.liveSkyRateHz});
                // The seek deferral's before and after, as two blocks of one process. A shell loop
                // over two builds would compare two runs, which §3 of
                // docs/application-performance.md forbids, and on a machine whose load average
                // moved from 6.7 to 51.0 during the previous measurement that is a practical
                // constraint rather than a pedantic one.
                engine_->setInteractiveSeekBudget(spec.eagerSeek ? 0.0 : 2.0);
            }
            const int group = withinBlock < options_.uiAbSettle
                                  ? core::PhaseProfiler::kNoGroup
                                  : abGroups[static_cast<std::size_t>(arm)];
            prof.setFrameGroup(group);
            // The same label on the interaction records, so an A/B's two halves stay two halves.
            // The settling frames belong to no arm here for the same reason they belong to none
            // there: an arm inherits its predecessor's deferral timers, and this change is *about*
            // a deferral timer.
            core::interactions().setGroup(group);
        }
        probe2::frame().clear(); // TEMPORARY: ui-responsiveness phase 2
        // The interaction log's frame boundary. Clearing the input slot here is what stops an
        // interaction opened on a quiet frame inheriting the previous frame's event and
        // reporting a latency that spans a gesture nobody made.
        core::interactions().beginFrame(framesRendered);
        const std::uint64_t allocsAtFrameStart = core::allocCounters().allocations;
        // Last frame's canvas. Events are read before this frame is laid out, so this is the most
        // recent answer there is; on a still window it is the current one.
        if (panel_ != nullptr) {
            canvas_ = panel_->canvas();
        }
        // Before anything else in the frame: a request made last frame is honoured now, so the
        // "Opening ..." frame it set up has already been presented. See `loadAny`.
        servicePendingOpen();
        serviceStudioOpen(); // ADR-3072
        // ADR-2297: no load can be running at the top of a frame (loads own the main thread), so the "Opening" pill
        // survives only while a deferred open is still waiting for its frame. Every open path ends here.
        if (panel_ != nullptr) {
            panel_->loading.frameStarted(pendingOpen_.has_value());
        }
        serviceOpenSequence(framesRendered);
        serviceProjectSwitch();
        laps_.lap("opening");
        const auto eventsStart = std::chrono::steady_clock::now();
        newestInputNs_ = 0;
        auto events = window_->pollEvents([this](const SDL_Event& e) { handleInputEvent(e); });
        prof.add(kPhEvents, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                        eventsStart).count());
        laps_.lap("window events");
        // ADR-440: quit is a close like any other. The `break` is deferred until the modal has
        // been answered, which needs frames to draw -- so the event raises the prompt and
        // `quitting_` carries the answer back here. A project with nothing to lose still leaves on
        // this line, because `requestClose` runs the action immediately when it is not dirty.
        if (events.quit) {
            quitting_ = quitting_ || (updates_ != nullptr && updates_->state() == updates::Updates::State::Restarting); // answered
            handleQuitEvent();
        }
        if (quitting_) {
            break;
        }
        takeHandedFiles(events.droppedFiles);
        if (window_->minimised()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        if (events.resized || pendingResize_) {
            pendingResize_ = false;
            context_->configureSurface(window_->pixelWidth(), window_->pixelHeight());
            if (auto r = renderer_->resize(window_->pixelWidth(), window_->pixelHeight()); !r) {
                log::error("resize: {}", r.error().message);
            }
        }

        serviceViewportMotion();

        if (options_.stressSeed != 0) {
            for (int i = 0; i < 3; ++i) {
                stressStep(*engine_, stressRng, static_cast<std::uint64_t>(framesRendered));
            }
            // The stress driver stands in for a user and reaches the engine directly, so it has to
            // say so: without this its edits are indistinguishable from the engine's own writeback
            // and are absorbed. Found by running it and watching nothing happen (ADR-387).
            dirtyTouches_.touch();
        }
        if (!engineShaderWatcher_.poll().empty()) {
            if (auto r = renderer_->reloadEngineShaders(); !r) {
                panel_->setStatus(r.error().message);
            } else {
                panel_->setStatus("engine shaders reloaded");
            }
        }
        // The world is rendered at the size of the canvas, not of the window. Everything downstream
        // follows from this one pair of numbers: the renderer's targets, the camera's aspect (the
        // scene renderer takes it from its own HDR target) and the pixel a click resolves to.
        // Before the first frame is laid out there is no canvas, and the window is the best guess.
        const float pixelScale = std::max(window_->pixelScale(), 1e-3f);
        std::uint32_t cw = window_->pixelWidth();
        std::uint32_t ch = window_->pixelHeight();
        // The canvas's pixels, times the editor's render scale. The scale is the editor's one
        // lever on what the world costs: the canvas is the display's backing scale times its own
        // size, so on a Retina screen it is several times the pixel count the renderer's benchmarks
        // quote, and the person at the keyboard had no way to say "softer, but keep up". The
        // default is 1.0, which is every canvas pixel and exactly what this did before.
        const float renderScale =
            panel_ != nullptr ? std::clamp(panel_->canvasRenderScale, 0.25f, 1.0f) : 1.0f;
        if (canvas_.valid()) {
            cw = std::max(1u, static_cast<std::uint32_t>(std::lround(canvas_.width * pixelScale * renderScale)));
            ch = std::max(1u, static_cast<std::uint32_t>(std::lround(canvas_.height * pixelScale * renderScale)));
        }
        // ---- the output preview (ADR-246) ----------------------------------------------------
        //
        // The one substitution the whole feature is. When the canvas is showing the output frame,
        // the extent comes from the preview's geometry instead of from the canvas's -- and because
        // that extent carries the *output's* aspect ratio, everything downstream follows: the
        // renderer's HDR target, `Camera::projection(aspect)`, the froxel grid, the terrain LOD's
        // frustum and the pixel a click resolves to. The picture in the frame is not an
        // approximation of the deliverable's framing; it is the deliverable's framing, produced by
        // the same code from the same camera at a different number of samples.
        //
        // The editor's own render scale is deliberately *not* applied on top. `canvasRenderScale`
        // is "soften the workspace to keep the frame rate up" (ADR-084); the preview's own quality
        // rung is the lever here, and two multiplying scales would make the number the toolbar
        // reports a lie.
        const ui::PreviewRender previewExtent =
            panel_ != nullptr ? panel_->previewRender() : ui::PreviewRender{};
        const bool previewFramed = previewExtent.width > 0 && previewExtent.height > 0;
        if (previewFramed) {
            cw = previewExtent.width;
            ch = previewExtent.height;
        }
        // ADR-3343: in Perform the live target is what the audience is shown: the project's output frame shape, at the
        // size Perform's room asks for, or the whole frame when an output or a share takes it.
        if (store_ != nullptr && store_->workspace.current == ui::shell::WorkspaceId::Perform) {
            const RenderSettings& frame = engine_->renderSettings();
            const bool published = share_.isOpen() || outputs_.openCount() > 0;
            const ui::studio::TargetSize wanted = ui::studio::performTargetSize(
                {frame.width, frame.height}, performRoomPixels_.width, performRoomPixels_.height, published);
            const ui::studio::TargetSize current{renderWidth_, renderHeight_};
            if (wanted.width > 0 && !(published ? current == wanted : ui::studio::keepTarget(current, wanted))) {
                cw = wanted.width;
                ch = wanted.height;
            } else if (renderWidth_ > 0) {
                cw = renderWidth_;
                ch = renderHeight_;
            }
        }
        // ADR-2363: a pinned canvas is exactly what it says, whatever the window, the layout, the render scale or the
        // output frame. The panel letterboxes the picture at this aspect, so a click still resolves to its pixel.
        if (options_.canvasSize) {
            cw = options_.canvasSize->first;
            ch = options_.canvasSize->second;
        }
        // While the Live panel is projecting (ADR-1026), the one render this frame makes is for the
        // projector, so it is sized to the projection window's own pixels, not the editor canvas's.
        // The canvas then shows no picture (ControlPanel hides it), so nothing renders "for the
        // workspace": no pixels are spent on a canvas-shaped frame nobody is meant to watch.
        if (projection_.state() == Projection::State::Running) {
            if (const Output* out = outputs_.find(kProjectionOutputName);
                out != nullptr && out->pixelWidth() > 0 && out->pixelHeight() > 0) {
                cw = std::max(1u, static_cast<std::uint32_t>(std::lround(out->pixelWidth() * renderScale)));
                ch = std::max(1u, static_cast<std::uint32_t>(std::lround(out->pixelHeight() * renderScale)));
            }
        }
        // A new size only takes effect once it has held still for a few frames. Following every
        // frame of a splitter drag would be more correct and much worse: each size is a new render
        // target and a new texture view, and ImGui's WebGPU backend caches a bind group per view
        // for the life of the context. The picture stretches slightly for those few frames and is
        // exact the moment the splitter is let go.
        if (cw != pendingWidth_ || ch != pendingHeight_) {
            pendingWidth_ = cw;
            pendingHeight_ = ch;
            pendingFrames_ = 0;
        } else {
            ++pendingFrames_;
        }
        constexpr int kResizeSettleFrames = 6;
        if ((cw != renderWidth_ || ch != renderHeight_) &&
            (renderWidth_ == 0 || pendingFrames_ >= kResizeSettleFrames)) {
            if (auto r = renderer_->resize(cw, ch); !r) {
                log::error("canvas resize: {}", r.error().message);
            } else {
                renderWidth_ = cw;
                renderHeight_ = ch;
            }
        }
        if (panel_ != nullptr && !options_.liveAntialias.has_value()) {
            const float floor = settings_.liveAntialias ? rendering::kLiveAntialiasFloor : 0.0f;
            if (renderer_->qualitySettings().antialiasFloor != floor) {
                rendering::QualitySettings q = renderer_->qualitySettings();
                q.antialiasFloor = floor;
                renderer_->setQualitySettings(q);
                log::info("live anti-aliasing: {}", settings_.liveAntialias ? "fxaa" : "off");
            }
        }
        // ADR-3124: compressed material textures, in Studio's interactive viewport only (offline renders keep RGBA8 so a
        // sequence never changes mid-render). The cache is one folder for every project, in the person's caches
        // (ADR-3385). A show pauses encoding.
        if (store_ != nullptr) {
            static const bool disabledByEnv = [] {
                const char* v = std::getenv("AVGEN_TEXTURE_COMPRESSION");
                return v != nullptr && std::string_view(v) == "0";
            }();
            rendering::TextureCompressionSettings tc = renderer_->textureCompression();
            tc.enabled = !disabledByEnv;
            static const std::filesystem::path textures = assets::sharedTextureCacheDir(platform::cacheDirectory());
            tc.cacheDir = textures;
            tc.encodingAllowed = !(host_ != nullptr ? host_->local().showState() : currentShowState()).active;
            footage::holdReading(!tc.encodingAllowed); // ADR-3296: a filmed take waits for the show to end
            panel_->settings.poll();
            renderer_->setTextureCompression(tc);
        }
        // ---- the live quality ladder (§15-§17, ADR-1080..1085) ----------------------------------
        //
        // Applied here, after `renderWidth_`/`renderHeight_` are settled, because the scale is a
        // fraction *of* the canvas: `setQualitySettings` re-resolves the scene target from the
        // output size the renderer already holds. It is deliberately downstream of the canvas
        // sizing and upstream of everything that reads the frame, so the picture the canvas shows
        // is the output size whatever rung is in force -- that is what makes this a presentation
        // change and not a change to what the frame is *of* (§33/§34).
        if (panel_ != nullptr) {
            serviceLiveQuality();
            rememberLiveRung(); // ADR-3062
        }
        // The final texture has to exist before the panel draws, because the canvas window shows it
        // and ImGui records the texture id while it lays the frame out -- the drawing into it
        // happens later in the same encoder, so the image is this frame's, not the last one's.
        const auto resizeStart = std::chrono::steady_clock::now();
        const bool retiringView = finalTexture_ != nullptr &&
                                  (finalWidth_ != renderWidth_ || finalHeight_ != renderHeight_);
        if (auto r = ensureFinalTexture(renderWidth_, renderHeight_); !r) {
            log::error("final texture: {}", r.error().message);
            return 2;
        }
        if (retiringView) {
            // The view the canvas was showing is gone. Nothing else releases the bind group ImGui
            // built for it, and that bind group is the last reference to a whole render target.
            imgui_->forgetCachedTextures();
        }
        // The preview's view state, when it has moved and the throttle is due. Same shape and same
        // reason as `ControlPanel::serviceLayoutStore`: ImGui writes these flags straight through,
        // so there is no hook to set a dirty bit in and the honest thing is to compare.
        if (panel_ != nullptr && !settingsPath_.empty()) {
            const bool moved = !(panel_->preview == settings_.preview) ||
                               panel_->editor.cleanView != settings_.viewportCleanView ||
                               (!options_.renderPreview &&
                                renderPreview_.enabled != settings_.renderFramePreview);
            const double now = ImGui::GetTime();
            if (moved && now - lastPreviewSave_ > 2.0) {
                lastPreviewSave_ = now;
                saveSettings();
            }
        }
        if (panel_ != nullptr) {
            panel_->canvasTexture = reinterpret_cast<std::uint64_t>(finalView_.Get());
            panel_->environmentBehind = renderer_->environmentAwaitingRebuild();
            // The resolution the toolbar validates a custom size against is the adapter's, not a
            // constant (output-preview spec §5.3).
            panel_->maxTextureDimension = context_->capabilities().limits.maxTextureDimension2D;
            // The target has been asked for but not yet built: the settle above holds a new extent
            // for a few frames, and during those the picture on screen is the old size stretched.
            // Saying so is the difference between "busy" and "ignored the click" (spec §15).
            panel_->previewResizing = previewFramed && (cw != renderWidth_ || ch != renderHeight_);
            // ---- the camera indicator, and the one seam a camera system would arrive at --------
            //
            // This engine has exactly one camera: `scene::Scene::camera`, rewritten every frame by
            // `Composition::applyParameters` from the `camera/*` parameters. There is no camera
            // list, no camera entity and no selection -- the shot system bakes its cameras down to
            // keys on `camera/position` and `camera/target`, so a directed shot and a hand-flown
            // viewport differ in *what writes the parameters*, never in which camera is read.
            //
            // So the preview does not choose a camera and must not: it renders `engine_->scene()`,
            // which already holds whatever the authoritative answer is this frame. All that is left
            // to report is what is driving it, which is what this line does. If a camera-selection
            // system is added, it will publish its choice by writing those same parameters, and
            // this indicator is the only line here that will need to know its name.
            // ADR-245 published the answer this used to guess at. `cameraLooksDirected` could only
            // ever say "something is driving the camera"; `activeCamera()` says *which* camera and
            // *why*, which is the difference between "shot camera" and "UFO Watch -- abduction".
            const scene::ActiveCameraState active = engine_->activeCamera();
            switch (active.reason) {
            case scene::ActiveCameraReason::Event:
                panel_->previewCameraLabel =
                    active.eventName.empty()
                        ? active.name + " -- event"
                        : fmt::format("{} -- {}", active.name, active.eventName);
                break;
            case scene::ActiveCameraReason::Shot:
                panel_->previewCameraLabel = active.name + " -- shot";
                break;
            case scene::ActiveCameraReason::Default:
            default:
                // Nothing is directing, so the old distinction is still the useful one: is the
                // camera where the Auto-director put it, or where the person dragged it?
                panel_->previewCameraLabel =
                    cameraLooksDirected(*engine_) ? active.name + " -- directed" : "viewport camera";
                break;
            }
            if (active.blending()) {
                panel_->previewCameraLabel += fmt::format("  ({:.0f}%)", active.blend * 100.0f);
            }
            // ADR-391: the label above says what the *film* is on, which is the truth and is what
            // the Cameras panel needs. It is not necessarily what this frame was rendered through,
            // and the indicator's job is the second question. Said as a prefix rather than by
            // replacing the film's answer, because "you are flying, and the film is on UFO Watch"
            // is one fact with two halves and dropping either one is how somebody concludes the
            // director has stopped working.
            const scene::ViewportView shown = effectiveViewportView();
            if (!shown.showsFilm()) {
                if (shown.mode == scene::ViewportCamera::Editor) {
                    panel_->previewCameraLabel = "editor view  (film: " + panel_->previewCameraLabel + ")";
                } else {
                    const scene::CameraRig* rig = engine_->composition() != nullptr
                                                      ? engine_->composition()->cameraDirection().find(shown.camera)
                                                      : nullptr;
                    panel_->previewCameraLabel = fmt::format("through {}  (film: {})",
                                                             rig != nullptr ? rig->name : std::string("?"),
                                                             panel_->previewCameraLabel);
                }
            }
            // What the toolbar draws, and why it is not always what was asked for.
            panel_->viewportView = viewportView_;
            panel_->viewportViewForced = !viewportView_.showsFilm() && shown.showsFilm();
            panel_->viewportViewNote.clear();
            if (panel_->viewportViewForced) {
                if (ui::modeShowsOutputFrame(panel_->preview.mode) && !viewportKeepsFilm()) {
                    panel_->viewportViewNote = "the canvas is in " +
                                               std::string(ui::previewViewModeLabel(panel_->preview.mode)) +
                                               " mode, which shows what renders";
                } else if (engine_->composition() == nullptr) {
                    panel_->viewportViewNote = "this scene has one fixed camera";
                } else {
                    panel_->viewportViewNote = showInProgress() ? "a show is on" : "an output or share is presenting this frame";
                }
            }
        }
        prof.add(kPhResize, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                      resizeStart).count());

        // ---- the swapchain wait, and then the frame ------------------------------------------
        //
        // The wait comes *before* the input is sampled and the frame is built, which is the reverse
        // of the obvious order and the point of it.
        //
        // Under Fifo this wait is however long the CPU must stand still before a swapchain image is
        // free: the vsync pace when the frame is cheap, the GPU's backlog when it is not -- 15.6 ms
        // of a 17.2 ms frame on the world scene. Building the UI before it meant the picture that
        // reached the screen was built from input sampled a whole wait earlier, so every millisecond
        // the GPU fell behind was also a millisecond of staleness in the pointer. The frame rate did
        // not show it; input-to-present latency did, at 17.2 ms median where the work is 1.6.
        //
        // So: wait first, then read whatever the device produced during the wait, then build the
        // frame from it. The queue is pumped twice per frame -- the first pass takes the
        // window-level events (resize, close, dropped files) that have to be acted on before a
        // surface image is asked for at all, and this pass takes the input. Nothing is dropped:
        // both passes go through the same handler and the same ImGui backend, and the second pass's
        // window events are merged into the first's.
        laps_.lap("canvas");
        const auto workBeforeAcquire = std::chrono::steady_clock::now();
        auto view = context_->acquireSurfaceView();
        const auto workAfterAcquire = std::chrono::steady_clock::now();
        laps_.lap("picture wait");
        // A WAIT, not work, and not GPU time either: this is how long the CPU stood still because
        // no swapchain image was free. Under Fifo it is the vsync pace when the frame is cheap and
        // the GPU's backlog when it is not. Naming it as a wait is the whole point -- a number that
        // grows when the GPU is the bottleneck must not be read as the CPU getting slower.
        prof.add(kPhAcquire,
                 std::chrono::duration<double, std::milli>(workAfterAcquire - workBeforeAcquire).count());
        if (!view) {
            // Nothing has been submitted to ImGui yet this frame -- the UI is built below, after
            // the wait -- so there is no frame to end here.
            log::warn("frame skipped: {}", view.error().message);
            // ADR-3353: a window nobody can see may get no picture to draw into. Renders and assistant requests go on.
            if (ai_) {
                ai_->pump();
            }
            if (host_->hasJobs()) {
                (void)host_->stepJobs();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            continue;
        }
        // Late input. Anything the pointer or keyboard produced while the CPU was waiting above is
        // in the queue now, and this frame uses it rather than showing it one frame later.
        {
            const auto lateStart = std::chrono::steady_clock::now();
            if (uiScript_.active()) {
                // The script stands in for the device, so it produces its events where a device's
                // would be: just before the poll that consumes them. Pushing them at the top of the
                // frame instead would date every synthetic event by a whole wait and quietly make
                // the measurement insensitive to the very thing being measured.
                core::PhaseProfiler::Scope scope(prof, kPhScript);
                uiScript_.step(*engine_, panel_.get(), *window_, static_cast<std::uint64_t>(framesRendered));
            }
            const platform::FrameEvents late =
                window_->pollEvents([this](const SDL_Event& e) { handleInputEvent(e); });
            events.quit = events.quit || late.quit;
            // This frame's surface is already configured and its image already acquired, so a
            // resize that arrives now is next frame's business.
            pendingResize_ = pendingResize_ || late.resized;
            takeHandedFiles(late.droppedFiles);
            prof.add(kPhEvents,
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - lateStart).count());
            if (events.quit) {
                handleQuitEvent();
            }
            if (quitting_) {
                break;
            }
        }

        // The editor's UI for this frame. ADR-1610 (late latch): while live input drives the scene, it is built here,
        // before the engine update, so the update -- which takes the newest audio analysis, MIDI and signals -- runs as
        // late in the CPU frame as it can, just before the render records. The UI then reads the previous frame's
        // engine state (one frame, as its meters always were) and its edits reach this frame's update instead of the
        // next. Off for scripted UI runs, captures, A/B measurements and render jobs, which time the old order.
        auto buildUi = [&]() {
            {
                core::PhaseProfiler::AllocScope scope(prof, kPhUi, kPhAllocUi);
                imgui_->newFrame();
                // A panel that is closed is not drawn at all, so focusing it does nothing: the capture
                // comes back showing whichever tab happened to be in front, and it looks like a
                // successful capture of the wrong panel. Opened *before* the draw, raised after it.
                if (options_.captureUi) {
                    for (const std::string& name : options_.captureUiPanels) {
                        if (bool* open = panel_->layout().slot(name); open != nullptr) {
                            *open = true;
                        }
                    }
                }
                // ADR-440. Before the panels rather than after, so the title and the menus agree with
                // the modal about whether there is anything to lose, and so the widget-activity signal
                // it reads is the previous frame's -- the window it is asking about.
                sampleProjectDirtyIfIdle();
                drawStudioShell(stats);
                drawCameraModals();
                // After the panels, so the modal is submitted last and is on top of everything it is
                // blocking (ADR-440). Inside the ImGui frame, because that is the only place a popup
                // exists.
                serviceCloseGate();
                drawProjectExperience(); // ADR-2275: Home, the project sheets, banners, Overview
                // Raised *after* the panels are submitted, because ImGui cannot focus a window it has
                // not seen this frame. The focus lands on the next frame, which is why the capture frame
                // defaults to well after the layout settles.
                if (options_.captureUi) {
                    for (const std::string& name : options_.captureUiPanels) {
                        ImGui::SetWindowFocus(name.c_str());
                    }
                }
            }
        };
        const bool uiBuiltEarly = options_.liveLateLatch.value_or(true) && engine_->liveInputOn() && !uiScript_.active() &&
                                  !options_.captureUi && !abRunning && !host_->jobInLoop();
        if (uiBuiltEarly) {
            buildUi();
        }
        lastLateLatch_ = uiBuiltEarly;

        // The panel edited these in place during the last frame's UI; carry them to the copy the
        // project file is written from, and take a loaded project's copy back (ADR-225).
        syncDirectorSettings();

        // Before the clock, so a shot re-cut this frame is the shot this frame renders.
        if (auto redirected = refreshDirection(*engine_, cameraDirection_); !redirected) {
            log::warn("direct: {}", redirected.error().message);
            if (panel_) {
                panel_->setStatus("could not re-cut the shot: " + redirected.error().message);
            }
        } else if (panel_ != nullptr) {
            if (*redirected == Redirect::Recut) {
                renderer_->resetTemporalHistory();
                panel_->setStatus(fmt::format("camera re-cut for {} hero(es)",
                                              engine_->composition()->heroes().size()));
            } else if (*redirected == Redirect::HandedBack) {
                renderer_->resetTemporalHistory();
                panel_->setStatus("no heroes left: the camera is back with the viewport, and the "
                                  "director's cut is kept");
            } else if (*redirected == Redirect::Stale) {
                // ADR-582: a moved hero no longer re-cuts by itself; say what would.
                panel_->setStatus("a hero moved since this cut was made. The cut is unchanged; "
                                  "Enable Auto-director re-cuts it for where the heroes are now.");
            }
        }

        FrameTime time = watching_ != nullptr ? watching_->time() : engine_->tick(clock);
        lastTime = time;
        // The outstanding interactive seek, honoured here and nowhere else: once per frame, in a
        // named place, *before* the update that derives the scene from it -- so the frame that pays
        // for a seek also carries its result, instead of showing the previous second's world.
        //
        // Deliberately not inside `panel_->draw`. A panel calling `seekSeconds` from inside its own
        // draw put the cost in `ui.build`, which is the phase every budget in
        // docs/application-performance.md §11 is written against, and made "the UI is slow" the
        // only available description of a world evaluation. It is a phase of its own now.
        {
            core::PhaseProfiler::Scope scope(prof, kPhSeekService);
            const bool performed = engine_->serviceSeekRequest(stats.frameIntervalMs);
            if (performed && slowPhaseMs() > 0.0) {
                log::debug("seek serviced at frame {}", framesRendered);
            }
        }
        const std::uint64_t discontinuity = engine_->transport().discontinuityRevision();
        if (discontinuity != lastTransportDiscontinuity_) {
            renderer_->resetTemporalHistory();
            lastTransportDiscontinuity_ = discontinuity;
        }
        // ADR-410: publish what the ring holds, so the panel's settling badge is the renderer
        // reporting rather than the UI guessing. Pushed every frame because the whole point is
        // that it changes as the history refills after a seek.
        {
            const auto& t = renderer_->stats().temporal;
            engine_->setTemporalHistoryReport(scene::TemporalHistoryReport{
                .framesValid = t.framesValid, .framesNeeded = t.framesNeeded, .stalled = t.stalled,
                .bytes = t.historyBytes, .width = t.historyWidth, .height = t.historyHeight});
        }
        laps_.lap("interface");
        engine_->setViewport(renderWidth_, renderHeight_);
        // ADR-391, and *before* the update: the composition decides the frame's camera inside
        // `update`, so a mode pushed after it would be one frame late -- which is exactly long
        // enough for a click to be picked against the previous frame's camera.
        applyViewportView();
        {
            const std::uint64_t allocsBefore = core::allocCounters().allocations;
            const auto updateStart = std::chrono::steady_clock::now();
            if (watching_ != nullptr) {
                serviceTakePlayback(); // the take updates the engine
                if (watching_ != nullptr) {
                    time = watching_->time();
                    lastTime = time;
                }
            } else {
                engine_->update(time);
            }
            contactSounds_.update(*engine_, std::chrono::duration<double>(updateStart.time_since_epoch()).count());
            prof.count(kPhAllocEngine, static_cast<double>(core::allocCounters().allocations - allocsBefore));
            const double updateMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - updateStart).count();
            prof.add(kPhEngine, updateMs);
            if (slowPhaseMs() > 0.0 && updateMs > slowPhaseMs()) {
                log::warn("slow engine.update {:.1f} ms at frame {}: wrote {}", updateMs, framesRendered,
                          describeWrites(uiScript_));
            }
        }

        laps_.lap("engine update");
        stats.width = renderWidth_;
        stats.height = renderHeight_;
        stats.sceneWidth = renderer_->stats().width;
        stats.sceneHeight = renderer_->stats().height;
        stats.drawCalls = renderer_->stats().drawCalls;
        stats.triangles = renderer_->stats().triangles;
        stats.procedural = renderer_->stats().procedural;
        stats.simulation = renderer_->stats().simulation; // ADR-1119/1120
        stats.fieldAudio = renderer_->stats().fieldAudio; // ADR-1116
        stats.sdf = renderer_->stats().sdf;
        stats.particles = renderer_->stats().particles;
        stats.gpuFrameMs = renderer_->timeline().frameMs();
        lastCpuFrameMs_ = stats.cpuFrameMs;
        lastFrameIntervalMs_ = stats.frameIntervalMs;
        lastFps_ = stats.fps;
        lastGpuFrameMs_ = stats.gpuFrameMs;

        // The AI control plane's only claim on the frame (ADR-094, spec §38). Queued tool bodies
        // run here, on this thread, under a time budget -- the agent loop itself and every network
        // call are on a job worker and cannot reach the engine except through this queue. With no
        // task running this is one mutex and an empty-deque check.
        if (ai_) {
            core::PhaseProfiler::Scope scope(prof, kPhAi);
            ai_->pump();
            // No touch is recorded here: every assistant call is a Session call, which bumps the
            // project revisions itself (ADR-2154), and ADR-101 routes its edits into `edits_`.
        }
        laps_.lap("assistant");
        // ADR-2268: the operator session's frame, after the host queue it shares with the assistant has been pumped.
        serviceOperatorSession();
        serviceUpdates();
        if (engine_->saveWritten()) {
            engine_->finishSave(); // the files are there, or the write failed: the flow that asked hears it below
        }
        if (projectUi_ != nullptr) {
            projectUi_->service(); // ADR-2272
            serviceIterationAutosave();
        }
        serviceAutosave();
        serviceCleanup();

        laps_.lap("project and autosave");
        // ADR-186's limits in the viewport. Set every frame rather than on the checkbox's edge:
        // loading a project rebuilds the composition, and a policy applied once at the click would
        // be lost by the next scene the editor opened -- which is the same shape of defect as the
        // render settings the panel copied once at start-up.
        // ADR-2500: carry the live ladder's draw-distance lever (the renderer holds the GPU half; the CPU half
        // lives only in these limits, which this line used to reset to 1 on the frame after a rung change).
        scene::DetailLimits viewportLimits = viewportDetailLimits(
            liftViewportLimits_, renderer_ ? renderer_->qualitySettings().drawDistanceScale : 1.0f);
        // ADR-2470: Draft's crowd treatment, only while the view is Draft with the crowd Reduced and the limits are not lifted
        // (AVGEN_DRAFT_CROWD_OFF=1 turns it off: the A/B arm for Draft without the treatment, ADR-2470)
        static const bool draftCrowdOff = std::getenv("AVGEN_DRAFT_CROWD_OFF") != nullptr;
        viewportLimits.draftCrowd.on = !draftCrowdOff && !liftViewportLimits_ && renderer_ != nullptr &&
                                       renderer_->viewMode() == rendering::ViewMode::Draft &&
                                       renderer_->draftTreatment("crowd") == rendering::DraftTreatment::Reduced;
        engine_->setDetailLimits(viewportLimits);

        // ADR-364: what the application is doing this frame, and therefore what the viewport is
        // allowed to cost. Computed here -- before the jobs are stepped -- so that the frame in
        // which a render *starts* is already suspended, rather than one frame late.
        // ADR-364 (amended): only the operator's own render suspends the viewport; one an agent or Create's review set
        // started shares it at a reduced rate, so what the agents place is loaded and shown while it runs.
        const RenderActivity activity = host_->operatorJobInLoop() ? RenderActivity::OfflineRaster
                                        : host_->jobInLoop()       ? RenderActivity::ApiRaster
                                                                   : RenderActivity::Interactive;
        ViewportPolicy viewportPolicy = viewportPolicyFor(activity, settings_.suspendViewportDuringRender);
        // Said once on each edge, not per frame. The log is where a scripted arm can see it --
        // A feature whose only evidence is a tooltip is a feature no run can check.
        if (!viewportPolicy.drawWorld != viewportWasSuspended_) {
            viewportWasSuspended_ = !viewportPolicy.drawWorld;
            if (viewportWasSuspended_) {
                log::info("viewport: suspended for the {} (ADR-364)", renderActivityName(activity));
            } else {
                log::info("viewport: resumed after {} frame(s) not drawn",
                          viewportFramesSuspended_ - viewportSuspendedAtStart_);
                viewportSuspendedAtStart_ = viewportFramesSuspended_;
            }
        }
        // The Render workspace says whether it is suspended, and how many frames it has not drawn.
        // That count is the evidence the feature fired: a suspension that is on and reports
        // zero skipped frames is a suspension that is not happening, and a person can see it
        // (ADR-182 -- the arm has to be able to come out the other way, in the product and not
        // only in a test).
        viewportSuspended_ = !viewportPolicy.drawWorld;

        // ADR-2167: the show's GPU lock, on its edges only (tryAcquire, never a wait; a contended show retries
        // once a second). Then the GPU jobs, which do not start or step while a show runs.
        host_->updateShow();
        laps_.lap("show lock");
        enforceViewForShow(); // ADR-2204: an audience sees the final picture
        if (!currentShowState().active) { // ADR-3500: a show is never held up; they wait undrawn until it is over
            tryNewShaders();
        }
        // Background render (ADR-2165: Studio's host): a slice per UI frame.
        if (host_->hasJobs()) {
            core::PhaseProfiler::Scope scope(prof, kPhJob);
            (void)host_->stepJobs();
            // Collected before the job is released, so the final frame of a render is the one left
            // in the view rather than whatever the last UI poll happened to catch (ADR-320).
            serviceRenderPreview();
        }
        // Again, and outside the branch: the call above cannot run on a frame where there is no
        // job, so without this the panel would still be saying "live" about the last frame of a
        // render that ended, failed or was cancelled several minutes ago.
        serviceRenderPreview();
        serviceDirectorStills();
        serviceLiveSonic();
        // Input diagnostics (AVGEN_UI_SELFTEST=1): logs what ImGui and SDL each see of the
        // pointer, plus the raw event counts, so "the UI does not react to clicks" can be traced
        // to the event routing rather than the widgets.
        static const bool uiSelfTest = std::getenv("AVGEN_UI_SELFTEST") != nullptr;
        uiSelfTestEvents_ = uiSelfTest;
        if (!uiBuiltEarly) {
            buildUi();
        }
        // ADR-3063: the UI is laid out, so it is known whether anything shows the world this frame: a canvas (any
        // workspace that draws one), Perform (its show runs with or without a projection), an output, the projector or a share. Overview and Home show none,
        // and Neon Dreams opened into Overview drew its world at Ultra into a texture nobody saw. AVGEN_UNWATCHED_DRAW=1
        // is the A/B arm (draw it anyway, as before).
        if (panel_ != nullptr) {
            static const bool drawUnwatched = std::getenv("AVGEN_UNWATCHED_DRAW") != nullptr;
            const bool watched = drawUnwatched || panel_->canvasDrawnThisFrame() || performDrawing_ ||
                                 outputs_.openCount() > 0 || share_.isOpen() || projection_.active();
            // ADR-3452: an unwatched world is prepared, and a viewport over an unprepared one is not drawn until it is.
            const bool preparing = serviceWorldPrepare(watched, viewportSuspended_);
            viewportPolicy = viewportPolicyFor(activity, settings_.suspendViewportDuringRender, watched && !preparing);
            if (viewportPolicy.drawWorld == viewportWasUnwatched_ && !viewportSuspended_) {
                viewportWasUnwatched_ = !viewportPolicy.drawWorld;
                if (viewportWasUnwatched_) {
                    log::info("viewport: {}", watched ? "the world is not ready; drawing it once it is"
                                                      : "nothing shows the world; not drawing it");
                } else {
                    log::info("viewport: the world is shown again after {} frame(s) not drawn", viewportFramesUnwatched_);
                    viewportFramesUnwatched_ = 0;
                    renderer_->resetTemporalHistory(); // its history is of the frame drawn before the gap
                    ++heldFrameViewVersion_;           // and the Draft view's held frame is not this frame's picture
                }
            }
            if (!viewportPolicy.drawWorld && !viewportSuspended_) {
                ++viewportFramesUnwatched_;
            }
        }
        // A speed measurement has the GPU: the world is not drawn, except one picture between the runs of a long one.
        bool profilePicture = false;
        profilePaused_ = false;
        if (!profilePause_->running()) {
            profileCameraMoved_ = false;
            profilePictures_ = 0;
            profileView_ = viewportView_;
        } else {
            profileCameraMoved_ = profileCameraMoved_ || !(viewportView_ == profileView_);
            const ViewportUse use{.show = currentShowState().active ||
                                          (store_ != nullptr && (store_->show.active || store_->show.performanceMode)),
                                  .outputOpen = outputs_.openCount() > 0,
                                  .sharing = share_.isOpen(),
                                  .projecting = projection_.active(),
                                  .movedCamera = profileCameraMoved_};
            if (viewportPolicy.drawWorld && pausesForProfile(true, use)) {
                const std::uint64_t measured = profilePause_->measuredRuns();
                profilePicture = measured != profilePictures_;
                profilePictures_ = measured;
                profilePaused_ = true;
                viewportPolicy.drawWorld = profilePicture;
            }
        }
        if (profilePaused_ != profilePausedBefore_ || profilePicture) {
            profilePausedBefore_ = profilePaused_;
            renderer_->resetTemporalHistory(); // its history is of the frame drawn before the gap
            ++heldFrameViewVersion_;           // and the Draft view's held frame is not this frame's picture
        }
        // ADR-364 (amended): while a render nobody at the editor started runs, the world is drawn at the reduced
        // cadence. A frame that is not due leaves the last picture on the canvas, as a suspended one does, and is not
        // counted as suspended.
        if (viewportPolicy.drawWorld && viewportPolicy.reducedRate) {
            const auto nowAt = std::chrono::steady_clock::now();
            const double sinceMs = std::chrono::duration<double, std::milli>(nowAt - lastWorldFrameAt_).count();
            if (worldDrawDue(viewportPolicy, sinceMs)) {
                lastWorldFrameAt_ = nowAt;
            } else {
                viewportPolicy.drawWorld = false;
            }
        }
        // TEMPORARY (ui-responsiveness phase 2). The frame's UI state is now decided: the playhead
        // has been drawn wherever this frame's input put it and every widget has taken its new
        // value. Everything after this point records and presents a picture of a decision already
        // made -- so this is the moment "the UI acknowledged the input", as distinct from the
        // moment the pixels reach the compositor (`input->present ms`).
        if (probe2::frame().newestInputNs != 0) {
            const std::uint64_t nowNs = SDL_GetTicksNS();
            if (nowNs > probe2::frame().newestInputNs) {
                prof.add(kPhUiAck,
                         static_cast<double>(nowNs - probe2::frame().newestInputNs) / 1.0e6);
            }
        }
        // T5 for the interaction log, and the same instant for the same reason: the frame's UI
        // state is decided here.
        core::interactions().markSubmit();
        if (uiSelfTest && (time.frameIndex % 30) == 0) {
            const ImGuiIO& io = ImGui::GetIO();
            int wx = 0;
            int wy = 0;
            SDL_GetWindowPosition(window_->handle(), &wx, &wy);
            float gx = 0.0f;
            float gy = 0.0f;
            SDL_GetGlobalMouseState(&gx, &gy);
            float lx = 0.0f;
            float ly = 0.0f;
            SDL_GetMouseState(&lx, &ly);
            const bool keyboardFocus = SDL_GetKeyboardFocus() == window_->handle();
            const bool mouseFocus = SDL_GetMouseFocus() == window_->handle();
            log::info("ui-sdl: windowPos ({},{}) global ({:.1f},{:.1f}) local ({:.1f},{:.1f}) "
                      "keyboardFocus={} mouseFocus={} winFlags=0x{:x} sdlEvents motion={} buttons={} filtered={}",
                      wx, wy, gx, gy, lx, ly, keyboardFocus, mouseFocus,
                      static_cast<std::uint64_t>(SDL_GetWindowFlags(window_->handle())), uiMotionEvents_,
                      uiButtonEvents_, uiFilteredEvents_);
            std::string types;
            for (const auto& [type, count] : uiEventTypes_) {
                types += fmt::format("0x{:x}:{} ", type, count);
            }
            log::info("ui-types: {}", types.empty() ? std::string("(none)") : types);
            log::info("ui: display {:.0f}x{:.0f} scale {:.2f} mouse ({:.1f},{:.1f}) down={} captureMouse={} "
                      "hovered='{}' anyItemHovered={} dt={:.4f}",
                      io.DisplaySize.x, io.DisplaySize.y, io.DisplayFramebufferScale.x, io.MousePos.x, io.MousePos.y,
                      io.MouseDown[0], io.WantCaptureMouse,
                      ImGui::GetCurrentContext()->HoveredWindow != nullptr
                          ? ImGui::GetCurrentContext()->HoveredWindow->Name
                          : "(none)",
                      ImGui::IsAnyItemHovered(), io.DeltaTime);
        }

        // The swapchain image's size, not the window's: a resize in the late poll reaches the surface next frame
        // (ADR-2696).
        const std::uint32_t pw = context_->surfaceWidth();
        const std::uint32_t ph = context_->surfaceHeight();
        // The frame renders into the offscreen final texture; every projection output still
        // presents it through the output mapper (ADR-022), and the main window shows it inside the
        // editor's canvas (ADR-076).
        gpu::TargetView finalTarget{finalView_, wgpu::TextureFormat::BGRA8Unorm, renderWidth_,
                                    renderHeight_};
        gpu::TargetView target{*view, context_->surfaceFormat(), pw, ph};
        wgpu::CommandEncoder encoder = context_->device().CreateCommandEncoder();
        // Debug drawing (ADR-031): build this frame's inspection geometry from the World window's
        // options; an empty set costs nothing.
        if (panel_ && viewportPolicy.drawWorld) {
            core::PhaseProfiler::Scope scope(prof, kPhDebug);
            panel_->composition.stats = &compositor_->stats();
            rendering::DebugViewOptions options = panel_->world.debug;
            // The frustum overlay is drawn at the aspect the frame is *actually* being rendered at,
            // not the option's default: a box drawn at 16:9 over a 2:1 viewport is a wrong shape
            // that looks like a culling bug.
            if (renderHeight_ > 0) {
                options.frustumAspect = static_cast<float>(renderWidth_) / static_cast<float>(renderHeight_);
            }
            renderer_->setDiagnosticEntity(options.selectedEntity);
            renderer_->setDebugDepthTest(options.depthTest);
            transformHistory_.setSubject(options.selectedEntity);
            // The shadow views are LAST frame's: this call runs before `render()` fits this
            // frame's. Drawing a cascade one frame stale is the honest option and the note is here
            // so nobody reads a lagging box as a fitting bug -- the alternative, fitting a second
            // set here to draw, is the §37 trap the span exists to avoid.
            const rendering::ProceduralLodLevels lodLevels =
                rendering::readProceduralLodLevels(renderer_->procedurals(), engine_->scene(), options);
            rendering::buildDebugGeometry(renderer_->debugDraw(), engine_->scene(), options, time.renderTime,
                                          &transformHistory_, &lodLevels, renderer_->shadows().views());
            if (const scene::Composition* crowdHost = engine_->composition()) {
                rendering::buildCrowdDebug(renderer_->debugDraw(), options, crowdHost->crowdDebugPoints(),
                                           crowdHost->crowdDebugColors()); // ADR-2228
                rendering::buildCrowdDebug(renderer_->debugDraw(), options, crowdHost->navDebugPoints(),
                                           crowdHost->navDebugColors()); // ADR-2221: the navmesh's edges
            }
        }
        const rendering::ShaderFrameInputs shaderInputs{&engine_->shaderLayers(),
                                                        engine_->hasFrame() ? &engine_->latestFrame() : nullptr,
                                                        engine_->barPhase(), &engine_->waveform()};
        // ADR-364. `drawUi` is deliberately not consulted here: the interface is drawn
        // unconditionally a few lines below, and the field exists so that invariant is written down
        // rather than being true by accident. What this skips is the world -- the scene pass, the
        // post chain and the debug geometry -- into the same device the render is using.
        laps_.lap("jobs");
        if (!viewportPolicy.drawWorld && viewportSuspended_) {
            ++viewportFramesSuspended_;
        }
        // 114 D2 (U-11): the Draft view's held frame. Nothing about the picture changed for a few frames, so the last scene
        // image stays in `finalView_` and only the interface is redrawn. AVGEN_HELD_FRAME_OFF=1 is the A/B arm.
        const bool holdScene = viewportPolicy.drawWorld && holdSceneFrame(time.renderTime);
        if (holdScene != heldFrameWasHolding_) {
            heldFrameWasHolding_ = holdScene;
            if (holdScene) {
                log::info("viewport: held frame (the Draft picture is unchanged; {} drawn, {} held so far)",
                          heldFrame_.drawn(), heldFrame_.held());
            } else {
                log::info("viewport: held frame released after {} held frame(s) in all", heldFrame_.held());
            }
        }
        if (viewportPolicy.drawWorld && !holdScene) {
            // The CPU cost of *recording* the frame's commands. Not the GPU's cost of running them:
            // that is gpu::FrameTimeline's, is reported separately, and belongs to the renderer
            // effort rather than to this one.
            const std::uint64_t recordAllocsBefore = core::allocCounters().allocations;
            const auto recordStart = std::chrono::steady_clock::now();
            {
                const bool show = currentShowState().active || store_->show.active || store_->show.performanceMode;
                const api::EngineHostJobStats jobs = host_ != nullptr ? host_->jobStats() : api::EngineHostJobStats{};
                renderer_->setWorkContext({.edits = engine_->revisions().project,
                                           .show = show,
                                           .besideRender = jobs.running && jobs.lockHeld && !jobs.pausedForShow && !show});
            }
            if (auto r = renderer_->render(encoder, engine_->scene(), time, finalTarget, &shaderInputs); !r) {
                log::error("render: {}", r.error().message);
                return 2;
            }
            worldDrawnIdentity_ = engine_->scene().identity; // ADR-3452
            // ADR-3274: the world stopped part way: the canvas keeps the last frame, and the quality ladder answers below
            liveWorkStopped_ = !renderer_->stoppedWork().empty();
            ++worldFramesDrawn_;
            if (profilePause_->running() && !profilePicture) {
                profilePause_->drewWhileMeasuring();
            }
            const double recordMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - recordStart).count();
            prof.add(kPhRecord, recordMs);
            {   // TEMPORARY: phase 2
                const rendering::CpuFrameBreakdown& rr = renderer_->stats().cpu;
                prof.add(kPhRrUploads, rr.uploadsMs);
                prof.add(kPhRrProc, rr.proceduralMs);
                prof.add(kPhRrObjects, rr.objectsMs);
                prof.add(kPhRrFields, rr.fieldsMs);
                prof.add(kPhRrSdf, rr.sdfMs);
                prof.add(kPhRrLights, rr.lightsMs);
            }
            prof.count(kPhAllocRecord,
                       static_cast<double>(core::allocCounters().allocations - recordAllocsBefore));
            if (slowPhaseMs() > 0.0 && recordMs > slowPhaseMs()) {
                log::warn("slow render.record {:.1f} ms at frame {}: wrote {}", recordMs, framesRendered,
                          describeWrites(uiScript_));
            }
        }
        // The frame has published its diagnosis; keep it. Recording after the render and drawing
        // before it means the trail is one frame behind the picture, which is the honest ordering:
        // a trail drawn from a frame that has not been rendered would be a prediction.
        if (viewportPolicy.drawWorld && !holdScene) {
            transformHistory_.record(renderer_->diagnosticFrame());
        }
        laps_.lap("scene recording");
        // Clearing the window is the whole of the main window's present now: the editor draws the
        // frame into its canvas, and the world no longer covers the surface for the panels to be
        // painted over. The clear still has to happen, because ImGui's pass loads rather than
        // clears and the swapchain image it gets is whatever was last in it.
        {
            wgpu::RenderPassColorAttachment ground{};
            ground.view = *view;
            ground.loadOp = wgpu::LoadOp::Clear;
            ground.storeOp = wgpu::StoreOp::Store;
            ground.clearValue = {0.04, 0.04, 0.05, 1.0};
            wgpu::RenderPassDescriptor pass{};
            pass.label = "editor-ground";
            pass.colorAttachmentCount = 1;
            pass.colorAttachments = &ground;
            encoder.BeginRenderPass(&pass).End();
        }
        {
            core::PhaseProfiler::AllocScope scope(prof, kPhImgui, kPhAllocImgui);
            imgui_->render(encoder, target);
        }
        laps_.lap("interface recording");
        {
            core::PhaseProfiler::Scope scope(prof, kPhSubmit);
            // ADR-3061: the frame's last buffer proves itself and every split buffer before it (read back frames later).
            if (liveFrameCheck_ != nullptr) {
                (void)liveFrameCheck_->arm(encoder, "editor frame");
            }
            wgpu::CommandBuffer commands = encoder.Finish();
            context_->queue().Submit(1, &commands);
            if (liveFrameCheck_ != nullptr) {
                liveFrameCheck_->submitted();
            }
        }
        laps_.lap("submit");
        serviceLiveFrameCheck();
        // ADR-1609: this frame's start -> submit, with the newest landed GPU span (the readback lags a frame or two).
        liveLead_.add(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - frameWake).count(),
                      renderer_->timeline().frameMs());
        liveSubmittedMs_ = static_cast<double>(sonic::hostNowNs()) / 1.0e6;
        performDrawing_ = false;
        // The editor, as a picture. After Submit so Dear ImGui's draw has actually happened, and
        // before `present()` because the swapchain texture is only ours until then. This is the one
        // capture that contains the interface: `--capture` re-renders the scene and shows the world
        // with nothing on top of it.
        // ADR-2520: and a capture the acceptance demo asked for, at whatever frame its step reached.
        std::optional<std::filesystem::path> uiShot;
        bool demoShot = false;
        if (options_.captureUi && framesRendered >= options_.captureUiFrame) {
            uiShot = *options_.captureUi;
            options_.captureUi.reset();   // once, whatever happens next
        } else if (demoCapture_) {
            uiShot = std::move(demoCapture_);
            demoCapture_.reset();
            demoShot = true;
        }
        if (uiShot) {
            const std::filesystem::path path = *uiShot;
            gpu::Surface* surface = context_->primarySurface();
            const wgpu::Texture texture = surface != nullptr ? surface->currentTexture() : nullptr;
            if (texture == nullptr) {
                log::error("--capture-ui: no swapchain texture to read");
                uiCaptureFailed_ = true;
            } else if (auto image = gpu::readTexture8(
                           *context_, texture, texture.GetWidth(), texture.GetHeight(), // the image, not the window (ADR-2696)
                           surface->format() == wgpu::TextureFormat::BGRA8Unorm);
                       !image) {
                log::error("--capture-ui: {}", image.error().message);
                uiCaptureFailed_ = true;
            } else if (gpu::isBlankCapture(image->width, image->height, image->rgba)) {
                // Nothing was drawn, and the GPU said nothing: a command buffer the OS aborted (a frame past the
                // watchdog) reads back as this. No file is written, so a blank picture is never mistaken for a result.
                log::error("--capture-ui: the interface at frame {} is blank (every pixel identical or fully transparent); "
                           "the GPU did not run this frame's commands. Not written: {}", framesRendered, path.string());
                uiCaptureFailed_ = true;
            } else if (auto r = writeCapture(*image, path); !r) {
                log::error("--capture-ui: {}", r.error().message);
                uiCaptureFailed_ = true;
            } else {
                log::info("captured the interface ({}x{}) at frame {} to {}", image->width,
                          image->height, framesRendered, path.string());
            }
            if (options_.captureUiQuit && !demoShot) {
                uiCaptureDone_ = true;
            }
        }
        renderer_->collectFrameTimings();
        compositor_->collectTimings();
        if (panel_ != nullptr) {
            // Placement is the world editor's now (ADR-092): it plans and commits inside the UI
            // pass against the CPU ground probe, so a click no longer costs a GPU round trip and a
            // *hover* can show what the click would do. These two are kept in step with it so a
            // scripted or headless caller still has one place to arm a brush from.
            placementAssetId_ = panel_->editor.brushAssetId;
            placement_ = panel_->editor.brush;
            // What the Edit panel asked for: look at what is selected (ADR-2750: a glide, and lights and cameras count).
            if (panel_->editPanel.frameSelectionRequested) {
                panel_->editPanel.frameSelectionRequested = false;
                frameSelectionNow(false);
            }
            // ADR-2365: Shift-F, or Inspect's "Frame all": everything with bounds.
            if (frameAllRequested_) {
                frameAllRequested_ = false;
                frameSelectionNow(true);
            }
            // "Frame it" on a hero. The panel asks and the viewport answers, because the camera
            // belongs to the viewport: a panel that moved the camera itself would be a second thing
            // writing camera/position, and the two would fight during a drag.
            if (panel_->worldBuilder.focusRequest) {
                const world::HeroPoint& hero = *panel_->worldBuilder.focusRequest;
                ensureFreeCamera();
                // Framed on the hero's own bounding sphere at the field of view actually in use, so
                // a two-metre artefact and a thirty-metre tree each fill the frame rather than each
                // getting the same arbitrary stand-off.
                const float radius = std::max(hero.radius, hero.height * 0.5f);
                const glm::vec3 centre(hero.position.x, hero.position.y + hero.height * 0.4f,
                                       hero.position.z);
                setViewportPose(frameSphere(viewportPose(), centre, radius,
                                            engine_->scene().camera.effectiveFovY()));
                log::info("viewport: framed hero '{}'", hero.name);
                panel_->worldBuilder.focusRequest.reset();
            }
        }
        runViewportProbe(framesRendered);
        // After the frame is submitted, so the identifier and depth targets hold what the user
        // actually clicked on rather than the frame before it.
        {
            core::PhaseProfiler::Scope scope(prof, kPhPick);
            const bool pickWasPending = viewportPickPending_ && !viewportPickForNote_;
            serviceViewportPick();
            // ADR-2750: in Inspect a click on an object brings it into focus: the camera glides to frame it.
            if (pickWasPending && panel_ != nullptr && store_ != nullptr &&
                store_->workspace.current == ui::shell::WorkspaceId::Inspect &&
                !panel_->editor.selection.refs().empty()) {
                frameSelectionNow(false);
            }
        }
        laps_.lap("after submit");
        const auto workEnd = std::chrono::steady_clock::now();
        const auto presentStart = workEnd;
        context_->present();
        serviceStartReveal();
        if (liveLog_ && engine_->liveInputOn()) {
            writeLiveSonicLog(sonic::hostNowNs(), lastGpuFrameMs_);
        }
        if (options_.liveCapture && engine_->liveInputOn()) {
            captureLiveFrame(time);
        }
        if (uiCaptureDone_) {
            break;   // --capture-ui, without --capture-ui-stay: the picture is written, we are done
        }
        if (newestInputNs_ != 0) {
            // How old the input is by the time the frame carrying it is handed to the compositor.
            // Not the whole of what a person perceives -- scanout and the compositor's own queue are
            // past this point -- but it is the part the application controls, and the part that
            // moves when the loop is reordered.
            const std::uint64_t nowNs = SDL_GetTicksNS();
            if (nowNs > newestInputNs_) {
                prof.add(kPhLatency, static_cast<double>(nowNs - newestInputNs_) / 1.0e6);
            }
        }
        // TEMPORARY (ui-responsiveness phase 2): how long the *oldest* event in this frame's batch
        // waited. A backlog shows up here and nowhere else -- the newest event is by construction
        // young no matter how many stale ones were drained ahead of it.
        if (probe2::frame().oldestInputNs != 0) {
            const std::uint64_t nowNs = SDL_GetTicksNS();
            if (nowNs > probe2::frame().oldestInputNs) {
                prof.add(kPhOldestAck,
                         static_cast<double>(nowNs - probe2::frame().oldestInputNs) / 1.0e6);
            }
        }
        prof.add(kPhPresent, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                       presentStart).count());
        laps_.lap("present");
        const auto outputsStart = std::chrono::steady_clock::now();
        serviceProjection();
        serviceOpening();
        serviceLiveScenes();
        serviceTakes();
        laps_.lap("projection and takes");
        const wgpu::Texture openingPicture = this->openingPicture();
        if (outputs_.openCount() > 0) {
            if (auto r = outputs_.presentAll(*context_, finalTexture_, renderWidth_, renderHeight_,
                                            openingPicture ? &openingPicture : nullptr); !r) {
                log::warn("outputs: {}", r.error().message);
            }
        }
        laps_.lap("projection present");
        if (share_.isOpen()) {
            if (auto r = share_.publish(openingPicture ? openingPicture : finalTexture_, renderWidth_, renderHeight_); !r) {
                log::warn("share: {}", r.error().message);
            }
            if (fpsFrames % 30 == 0) {
                const auto st = share_.stats();
                panel_->shareOpen = true;
                panel_->shareFailed = !st.lastError.empty();
                panel_->shareStatus = panel_->shareFailed
                                          ? st.lastError
                                          : fmt::format("{} frames as \"{}\"{}", st.framesPublished, share_.name(),
                                                        st.clients < 0    ? std::string()
                                                        : st.clients == 0 ? std::string(", nobody is watching")
                                                                          : fmt::format(", to {}", st.clients));
            }
        }
        outputs_.pumpEvents(/*pumpQueue*/ false); // the primary window already pumped this frame
        notePictures(pacePeriodMs, paceRefreshHz);
        laps_.lap("share and picture times");
        prof.add(kPhOutputs, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                       outputsStart).count());
        {
            core::PhaseProfiler::Scope scope(prof, kPhEvProc);
            context_->processEvents();
        }
        laps_.lap("gpu events");

        const auto frameEnd = std::chrono::steady_clock::now();
        // CPU work excludes the swapchain wait inside acquire and the present call.
        // ...and the frame cap's own sleep (ADR-1107), which sits between `frameStart` and the work: counted, it
        // made the CPU read as one whole frame at the target and lit "the CPU alone is longer than a frame".
        stats.cpuFrameMs = std::max(0.0, std::chrono::duration<double, std::milli>((workBeforeAcquire - frameStart) +
                                                                                   (workEnd - workAfterAcquire))
                                                 .count() -
                                             paceWaitMs);
        lastFrameCostMs_ = std::max(stats.gpuFrameMs, stats.cpuFrameMs);
        stats.frameIntervalMs = std::chrono::duration<double, std::milli>(frameEnd - frameStart).count();
        prof.count(kPhAllocK,
                   static_cast<double>(core::allocCounters().allocations - allocsAtFrameStart) / 1000.0);
        {
            const std::uint64_t procGen = scene::proceduralRebuildCount();
            const std::uint64_t envBuild = rendering::environmentBuildCount();
            const std::uint64_t flatten =
                engine_->composition() != nullptr ? engine_->composition()->flattenCount() : lastFlatten;
            prof.count(kPhProcGen, static_cast<double>(procGen - lastProcGen));
            prof.count(kPhEnvBuild, static_cast<double>(envBuild - lastEnvBuild));
            prof.count(kPhFlatten, static_cast<double>(flatten >= lastFlatten ? flatten - lastFlatten : 0));
            lastProcGen = procGen;
            lastEnvBuild = envBuild;
            lastFlatten = flatten;
        }
        {
            // TEMPORARY (ui-responsiveness phase 2). `gpu.frame ms (GPU)` is a GPU timestamp read
            // out of gpu::FrameTimeline, not CPU wall clock around a GPU call -- it is two or three
            // frames behind, which over a 120-frame block is immaterial and inside one frame is not.
            const probe2::Frame& pr = probe2::frame();
            prof.add(kPhSeek, pr.seekMs);
            prof.add(kPhEntitySeek, pr.entitySeekMs);
            prof.count(kPhSeekCount, static_cast<double>(pr.seeks));
            prof.count(kPhSimBodies, static_cast<double>(pr.entitySimBodies) / 1000.0);
            prof.add(kPhCatchup, pr.analysisCatchupMs);
            prof.add(kPhUpdControl, pr.updControlMs);
            prof.add(kPhUpdSignals, pr.updSignalsMs);
            prof.add(kPhUpdMod, pr.updModulationMs);
            prof.add(kPhUpdCtrl, pr.updControllerMs);
            prof.add(kPhUpdOther, pr.updOtherMs);
            prof.count(kPhInputEvents, static_cast<double>(pr.inputEvents));
            prof.add(kPhMeshUp, pr.meshUploadMs);
            prof.add(kPhTexUp, pr.textureUploadMs);
            prof.count(kPhTexCount, static_cast<double>(pr.texturesUploaded));
            prof.add(kPhEnvMs, pr.environmentMs);
            prof.count(kPhMeshCount, static_cast<double>(pr.meshesUploaded));
            if (stats.gpuFrameMs >= 0.0) {
                prof.add(kPhGpuFrame, stats.gpuFrameMs);
            }
            // The scene's own extent, not the canvas's. `SceneRenderer::stats()` reports the
            // resolution the scene pass shaded deliberately (ADR-137 step 2), which is the number
            // every per-pixel figure in this document is a figure about.
            prof.count(kPhSceneMpx, static_cast<double>(renderer_->stats().width) *
                                        renderer_->stats().height / 1.0e6);
            // Fed the *interval*, not the CPU time: the controller is deciding whether a smaller
            // world would make frames arrive sooner, and `cpuFrameMs` excludes the swapchain wait
            // that a GPU-bound frame spends most of itself in.
            // ADR-1107: the whole interval, the frame cap's wait included. The interval only ever *caps* the
            // GPU span (ADR-1085), so a padded interval cannot be read as cost; it can only stop capping. And
            // when the cap waits, the GPU has finished the previous frame before the next is submitted, so the
            // span is not inflated by overlapping frames -- the case the interval cap exists for. Subtracting
            // the wait instead was measured to be wrong: the GPU works *during* the wait, so interval minus wait
            // read 3-5 ms on a 12 ms GPU frame, and the controller climbed and fell back every few seconds.
            // ADR-1362: the pacing the interval was taken under -- a capped loop's intervals are the deadlines the
            // viewer sees met or missed.
            autoResolution_.setPacing(pacePeriodMs, paceRefreshHz);
            // ADR-1493: the compiled-materials variant just replaced the interpreter -- forget the backoff the
            // interpreter's misses earned, so the controller climbs to what the compiled scene holds.
            if (const bool compiled = renderer_->compiledMaterialsActive();
                compiled != compiledMaterialsSeen_) {
                compiledMaterialsSeen_ = compiled;
                if (compiled) {
                    autoResolution_.forgetBackoff();
                }
            }
            const std::size_t rungBefore = autoResolution_.rung();
            const std::uint64_t revertsBefore = autoResolution_.stats().reverts;
            livePassGrowth_.note(renderer_->timeline().passes());
            const InteractiveResolution::Decision decision = autoResolution_.note(stats.gpuFrameMs, stats.frameIntervalMs);
            if (decision.changed) {
                // ADR-1600: a drop says why -- the misses that decided it and the pass that grew at the level left.
                if (decision.rung > rungBefore) {
                    const auto& ladder = autoResolution_.ladder();
                    LiveDropReason reason;
                    reason.fromLevel = liveQualityLevelName(ladder[rungBefore].level);
                    reason.toLevel = liveQualityLevelName(ladder[decision.rung].level);
                    const bool paced = autoResolution_.pacing().periodMs > 0.0;
                    reason.misses = paced ? autoResolution_.missesAtLastMove() : 0;
                    reason.missWindow = paced ? autoResolution_.settings().missWindowFrames : 0;
                    reason.gpuCostMs = autoResolution_.gpuAtLastMove();
                    reason.growth = livePassGrowth_.largestGrowth();
                    reason.revert = autoResolution_.stats().reverts != revertsBefore;
                    log::info("live quality: dropped {}; {}", reason.text(),
                              paced ? autoResolution_.countedText() : std::string("the loop is not capped"));
                    lastLiveDrop_ = std::move(reason);
                    ++liveDropSerial_;
                } else {
                    const auto& ladder = autoResolution_.ladder();
                    log::info("live quality: raised {}->{} after {} frames", liveQualityLevelName(ladder[rungBefore].level),
                              liveQualityLevelName(ladder[decision.rung].level), autoResolution_.framesAtLastMove());
                }
                livePassGrowth_.reset();
            }
            // ADR-2135: at the lowest level the ladder may use and still over the target, it says so -- once, in the
            // log, with the heaviest pass of the frame -- rather than sitting there several times over budget in
            // silence (Neon Dreams at 5K: Emergency, ~9x over, and only the Live panel's flag said anything).
            if (autoResolution_.takeUnsustainableNotice()) {
                std::string heaviest = "none reported";
                double heaviestMs = 0.0;
                std::vector<std::pair<std::string, double>> byLabel;
                for (const auto& pass : renderer_->timeline().passes()) {
                    auto it = std::find_if(byLabel.begin(), byLabel.end(),
                                           [&](const auto& e) { return e.first == pass.label; });
                    if (it == byLabel.end()) {
                        byLabel.emplace_back(pass.label, pass.ms);
                    } else {
                        it->second += pass.ms;
                    }
                }
                for (const auto& [label, ms] : byLabel) {
                    if (ms > heaviestMs) {
                        heaviest = label;
                        heaviestMs = ms;
                    }
                }
                const auto& ladder = autoResolution_.ladder();
                log::warn("live quality: cannot reach the {:.0f} fps target -- at {}, the lowest level, the GPU frame is "
                          "{:.1f} ms against a {:.1f} ms budget ({:.1f}x over); heaviest pass '{}' {:.1f} ms. Nothing is "
                          "left to lower; the editor stays at {} (said once)",
                          autoResolution_.settings().targetFps, liveQualityLevelName(ladder[autoResolution_.rung()].level),
                          autoResolution_.gpuCostMs(), autoResolution_.settings().budgetMs,
                          autoResolution_.gpuCostMs() / std::max(autoResolution_.settings().budgetMs, 1e-3), heaviest,
                          heaviestMs, liveQualityLevelName(ladder[autoResolution_.rung()].level));
            }
            // ADR-1086: the quality changes this frame *rendered with* (applied in serviceLiveQuality before the
            // render), whether the controller or a pinned level made them -- the frame to look at for a hitch.
            prof.count(kPhScaleChanges, static_cast<double>(liveTransitions_ - liveTransitionsProfiled_));
            liveTransitionsProfiled_ = liveTransitions_;
            // ADR-1087: the status line's GPU and CPU, smoothed over about a second so they can be read.
            const auto smooth = [](double& shown, double sample) {
                if (sample >= 0.0) {
                    shown = shown < 0.0 ? sample : shown + (sample - shown) * 0.05;
                }
            };
            // ADR-1085's reading, smoothed: the span, capped by the (smoothed, so mean) frame interval.
            smooth(liveGpuSpanShown_, stats.gpuFrameMs);
            smooth(liveIntervalShown_, stats.frameIntervalMs);
            liveGpuMsShown_ = liveIntervalShown_ > 0.0 && liveIntervalShown_ < liveGpuSpanShown_ ? liveIntervalShown_
                                                                                                 : liveGpuSpanShown_;
            smooth(liveCpuMsShown_, stats.cpuFrameMs);
        }
        // ---- the interaction log's end of frame -------------------------------------------------
        // Everything this frame caused is attributed to whatever interaction is open, then T6 is
        // taken. The counters are the half contention cannot corrupt: "one flatten and forty-four
        // texture uploads" is the same fact on an idle machine and on one at load average forty.
        {
            const probe2::Frame& pr = probe2::frame();
            const std::uint64_t flattenNow =
                engine_->composition() != nullptr ? engine_->composition()->flattenCount() : 0;
            core::interactions().addCounters(
                flattenNow >= interactionFlattenMark_ ? flattenNow - interactionFlattenMark_ : 0,
                pr.seeks, scene::proceduralRebuildCount() >= interactionProcGenMark_
                              ? scene::proceduralRebuildCount() - interactionProcGenMark_
                              : 0,
                pr.texturesUploaded, pr.entitySimBodies);
            interactionFlattenMark_ = flattenNow;
            interactionProcGenMark_ = scene::proceduralRebuildCount();
            core::interactions().addCpuMs(stats.cpuFrameMs);
            // Named as a wait, never folded into CPU work. `gpu.acquire WAIT` grows when the GPU
            // falls behind and reading it as the CPU getting slower is the mistake the phase
            // profiler's own header exists to prevent.
            core::interactions().addBlockedMs(
                std::chrono::duration<double, std::milli>(workAfterAcquire - workBeforeAcquire)
                    .count());
            if (stats.gpuFrameMs >= 0.0) {
                core::interactions().setGpuMs(stats.gpuFrameMs);
            }
            // ...and nothing is set when it is not, so `gpu` reports unavailable rather than 0.0 on
            // the first frames, where FrameTimeline genuinely has no completed frame to report.
            core::interactions().markFrameVisible();
        }
        bool liveProfileDone = false;
        if (liveProfileRunning || panel_ != nullptr) {
            LiveProfileFrame f;
            f.frameMs = stats.frameIntervalMs;
            f.gpuMs = stats.gpuFrameMs;
            f.cpuWorkMs = stats.cpuFrameMs;
            f.waitMs = prof.current(kPhAcquire) + prof.current(kPhPresent) + paceWaitMs;
            f.outputsMs = prof.current(kPhOutputs);
            f.uiMs = prof.current(kPhUi) + prof.current(kPhImgui);
            f.engineUpdateMs = prof.current(kPhEngine);
            f.renderRecordMs = prof.current(kPhRecord);
            f.updControlMs = prof.current(kPhUpdControl);
            f.updSignalsMs = prof.current(kPhUpdSignals);
            f.updModulationMs = prof.current(kPhUpdMod);
            f.updControllerMs = prof.current(kPhUpdCtrl);
            f.updOtherMs = prof.current(kPhUpdOther);
            f.analysisCatchupMs = prof.current(kPhCatchup);
            f.meshUploadMs = prof.current(kPhMeshUp);
            f.textureUploadMs = prof.current(kPhTexUp);
            f.environmentMs = prof.current(kPhEnvMs);
            f.render = renderer_->stats().cpu;
            for (const auto& entry : renderer_->timeline().passes()) {
                auto it = std::find_if(f.passes.begin(), f.passes.end(),
                                       [&](const auto& e) { return e.label == entry.label; });
                if (it == f.passes.end()) {
                    f.passes.push_back({entry.label, entry.ms});
                } else {
                    it->ms += entry.ms;
                }
            }
            f.unwritten = renderer_->timeline().unwrittenLabels(); // ADR-2232
            notePerformanceFrame(f); // ADR-1100: the Performance panel's rolling medians
            if (liveProfileRunning) {
                liveProfileDone = !noteLiveProfileFrame(f);
            }
        }
        // AVGEN_SLOW_FRAME_MS=<ms>: a frame whose interval passes this logs where all of it went -- the per-frame breakdown
        // a median cannot give, for finding what a single dropped frame was doing.
        if (slowFrameMs > 0.0 && stats.frameIntervalMs > slowFrameMs) {
            laps_.lap("bookkeeping");
            // What the scene's recording did, stage by stage, and what it waited for the GPU to finish (ADR-3274's bands).
            const rendering::CpuFrameBreakdown& r = renderer_->stats().cpu;
            std::string scene;
            for (const auto& [name, ms] : std::initializer_list<std::pair<const char*, double>>{
                     {"uploads", r.uploadsMs}, {"lights", r.lightsMs}, {"objects", r.objectsMs}, {"fields", r.fieldsMs},
                     {"simulation", r.simulationMs}, {"particles", r.particlesMs}, {"procedural", r.proceduralMs},
                     {"sdf", r.sdfMs}, {"shadows", r.shadowEncodeMs}, {"background", r.backgroundEncodeMs},
                     {"depth", r.depthEncodeMs}, {"scene pass", r.sceneEncodeMs}, {"volumes", r.volumeEncodeMs},
                     {"post", r.postEncodeMs}, {"tonemap", r.tonemapEncodeMs}, {"other", r.unattributedMs()}}) {
                if (ms >= 1.0) {
                    scene += fmt::format(" {} {:.1f},", name, ms);
                }
            }
            const gpu::WorkSlicer::Stats& s = renderer_->slicer().stats();
            log::warn("slow frame at frame {}, {:.2f} s: {}; scene recording:{} {} submitted early, {} waited for (longest {:.1f} ms{}{}){}{}; "
                      "all threads waited {:.1f} ms for a processor; {} pictures handed over and not yet shown",
                      framesRendered, time.renderTime, laps_.describe(), scene, s.cuts, s.waits, s.longestMs,
                      s.longestLabel.empty() ? "" : ", ", s.longestLabel, s.why.empty() ? "" : ": ", s.why, processorWaitMs() - slowFrameProcessorWait_,
                      pictures_.handover.given - pictures_.handover.reported);
        }
        prof.endFrame(stats.frameIntervalMs);
        ++fpsFrames;
        fpsAccum = std::chrono::duration<double>(frameEnd - fpsStart).count();
        if (fpsAccum >= 0.5) {
            stats.fps = fpsFrames / fpsAccum;
            fpsFrames = 0;
            fpsStart = frameEnd;
        }
        ++framesRendered;
        if (framesRendered == 60) {
            // The one number that decides what the world costs and that nobody quotes: the canvas is
            // a fraction of the window but at the display's backing scale, so an editor on a Retina
            // screen renders the world at several times the pixel count of a "1440x900" benchmark.
            // Logged once, so every run states what it actually rendered.
            log::info("canvas: world rendered at {}x{} px ({:.2f} Mpx) inside a {}x{} px window (scale {:.2f})",
                      renderWidth_, renderHeight_,
                      static_cast<double>(renderWidth_) * renderHeight_ / 1.0e6, window_->pixelWidth(),
                      window_->pixelHeight(), window_->pixelScale());
            const EngineStats& es = engine_->stats();
            log::info("engine.update allocations: control={} signals={} modulation={} controller={} other={}",
                      es.allocsControl, es.allocsSignals, es.allocsModulation, es.allocsController, es.allocsOther);
        }
        if (framesRendered % 120 == 0) {
            const auto& f = engine_->latestFrame();
            log::debug("frame {} t={:.2f}s fps={:.1f} cpu={:.2f}ms gpu={:.2f}ms bass={:.2f} mid={:.2f} treble={:.2f} scale={:.2f}",
                       framesRendered, time.renderTime, stats.fps, stats.cpuFrameMs, stats.gpuFrameMs,
                       f.bands[0], f.bands[2], f.bands[4],
                       engine_->params().ordered().empty() ? 0.0f : engine_->params().ordered().front()->finalComponent(0));
        }
        if (options_.frames >= 0 && framesRendered >= options_.frames) {
            break;
        }
        if (demoQuit_) {
            break; // ADR-2520: the demo is over; its project is the run's, so no close prompt
        }
        if (liveProfileDone) {
            break;
        }
        if (context_->deviceLost()) {
            log::error("GPU device lost; exiting");
            return 3;
        }
    }

    if (options_.capture) {
        if (auto r = captureFrame(lastTime, *options_.capture); !r) {
            log::error("capture: {}", r.error().message);
            return 4;
        }
    }
    if (liveProfileRunning) {
        // ADR-1090: a profile leaves the layout and the settings as it found them.
        return finishLiveProfile();
    }
    // The throttle means the last few seconds of toggling may not have reached the disk yet.
    // ImGui saves its own ini from DestroyContext, so the two halves of the layout land together.
    if (panel_) {
        panel_->saveLayout();
        // ADR-225/ADR-246. Written on the way out as well as when a toolbar toggle moves, because
        // the in-frame check below is throttled and the last thing someone does before quitting is
        // very often the thing they most want kept.
        if (!(panel_->preview == settings_.preview)) {
            saveSettings();
        }
    }
    if (options_.profileCpu) {
        // stderr rather than the log, so the table is not interleaved with timestamps and levels
        // and can be pasted into a document as it stands.
        std::fputs(cpuProfile_
                       .report(fmt::format("main-thread CPU, live editor, ui-script '{}'",
                                           options_.uiScript.empty() ? "idle" : options_.uiScript))
                       .c_str(),
                   stderr);
    }
    if (!abGroups.empty()) {
        // Always printed, with or without --profile-cpu: a `--ui-ab` run whose comparison has to be
        // asked for separately is a run somebody will take without it and then quote anyway.
        std::fputs(cpuProfile_
                       .compare(fmt::format("interleaved arms, one process, {} block(s) of {} frames",
                                            options_.uiAbBlocks, options_.uiAbFrames),
                                abGroups)
                       .c_str(),
                   stderr);
        for (const int g : abGroups) {
            std::fputs(cpuProfile_.report(fmt::format("arm '{}'", cpuProfile_.groupName(g)), g).c_str(), stderr);
        }
    }
    if (options_.profileCsv) {
        std::ofstream out(*options_.profileCsv);
        out << cpuProfile_.csv();
        log::info("frame phases written to {}", options_.profileCsv->string());
    }
    if (options_.latencyReport && !abGroups.empty()) {
        // One table per arm, never one pooled table: a summary that averaged the two halves of an
        // A/B would report their mean and call it a result.
        double loads[3] = {0.0, 0.0, 0.0};
        const double loadAverage = ::getloadavg(loads, 3) > 0 ? loads[0] : -1.0;
        for (const int g : abGroups) {
            std::fputs(core::formatReport(core::summarise(core::interactions(), g), loadAverage,
                                          fmt::format("arm '{}'", cpuProfile_.groupName(g)))
                           .c_str(),
                       stderr);
        }
    }
    if (options_.latencyReport) {
        // The load average is read here rather than quoted from memory: ADR-170 requires a timing
        // claim to state the contention it was taken under, and on this machine that ranges from 3
        // to 44 within one session.
        double loads[3] = {0.0, 0.0, 0.0};
        const double loadAverage = ::getloadavg(loads, 3) > 0 ? loads[0] : -1.0;
        std::fputs(core::formatReport(core::summarise(core::interactions()), loadAverage).c_str(),
                   stderr);
        if (core::interactions().overlaps() > 0) {
            log::warn("latency: {} overlapping interaction(s) -- two were in flight at once, which "
                      "the main thread's serialization says cannot happen. The older record of each "
                      "pair was discarded rather than merged.",
                      core::interactions().overlaps());
        }
    }
    if (options_.latencyCsv) {
        std::ofstream out(*options_.latencyCsv);
        out << core::formatCsv(core::interactions());
        log::info("interaction records written to {}", options_.latencyCsv->string());
    }
    // What the scripted editor run actually did, in order. This is the only record that survives a
    // run the machine cannot screenshot (ADR-092), so it is printed whether or not anything else is.
    for (const std::string& line : abEditLog) {
        log::info("{}", line);
    }
    for (const std::string& line : uiScript_.editLog()) {
        log::info("{}", line);
    }
    // TEMPORARY (ui-responsiveness phase 2): what the run actually rendered, at the END of it.
    // The existing line above is printed at frame 60, before a docked layout has settled, and a
    // rendering-sensitivity arm that cannot say what size its render target was is an arm that
    // cannot fail (ADR-182).
    // ADR-2363: and the window it was in and the display it was on, so a harness can mark an arm whose canvas, window
    // or display differs from what it asked for as INVALID rather than averaging it in.
    {
        std::string display = "unknown";
        if (window_ != nullptr) {
            const int idx = window_->displayIndex();
            for (const platform::DisplayInfo& d : platform::Window::displays()) {
                if (d.index == idx) {
                    display = fmt::format("{} '{}'{} scale {:.2f}", d.index, d.name, d.primary ? " (main)" : "", d.scale);
                }
            }
        }
        log::info("phase2: final canvas {}x{} px ({:.2f} Mpx), {} triangles, {} draw calls; pinned {}; window {}x{} px; "
                  "display {}",
                  renderWidth_, renderHeight_, static_cast<double>(renderWidth_) * renderHeight_ / 1.0e6,
                  renderer_->stats().triangles, renderer_->stats().drawCalls,
                  options_.canvasSize ? fmt::format("{}x{}", options_.canvasSize->first, options_.canvasSize->second)
                                      : std::string("no"),
                  window_ != nullptr ? window_->pixelWidth() : 0u, window_ != nullptr ? window_->pixelHeight() : 0u,
                  display);
    }
    if (!options_.uiScript.empty() || !options_.uiAb.empty()) {
        // ADR-2154's dev assertion, across the scripted arms: anything the arms changed that no revision
        // recorded is a writer that bypasses the edit history and the Session -- a false "clean" at Quit if
        // the close's own comparison did not catch it. `compareWithSaved` logs the differing paths.
        const SavedComparison c = engine_->compareWithSaved(UnrecordedChange::Report);
        log::info("unsaved changes after the script: revisions {} (project {}, saved at {}); the saved document "
                  "{} ({} path(s), {:.1f} ms){}",
                  engine_->revisions().dirty() ? "dirty" : "clean", engine_->revisions().project,
                  engine_->revisions().savedAt, !c.compared ? "was never taken" : c.differs ? "differs" : "matches",
                  c.pathCount, c.ms, c.unrecorded ? " -- UNRECORDED WRITER" : "");
    }
    log::info("rendered {} frames; GPU errors: {}", framesRendered, context_->errorCount());
    if (renderer_ && renderer_->liveSkyBuilds() > 0) {
        // ADR-1070: how often the live schedule rebuilt the sky's lighting, for a measurement to read.
        log::info("live sky: {} lighting builds spread across frames (at most {:.1f} a second)",
                  renderer_->liveSkyBuilds(), renderer_->liveSkyLighting().maxRateHz);
    }
    if (uiScript_.failedChecks() > 0) {
        log::error("ui script: {} check(s) failed", uiScript_.failedChecks());
        return 8;
    }
    if (uiCaptureFailed_) {
        return 9; // --capture-ui could not produce a picture: say so in the exit code, not only in the log
    }
    return context_->errorCount() == 0 ? 0 : 5;
}

RenderSettings Application::renderSettingsFromOptions() const {
    RenderSettings s = engine_->renderSettings();
    if (options_.render) {
        s.outputPath = *options_.render;
        s.output = RenderSettings::outputForPath(*options_.render);
    }
    if (options_.renderOutput) {
        s.output = *options_.renderOutput;
    }
    s.normalisePattern();
    // ADR-182: the diagnostic arms reach the offline renderer too. Without this `--disable water`
    // on a `--render` produced a byte-identical sequence -- an attribution arm that cannot fail.
    s.disablePasses = options_.disablePasses;
    s.qualityArms = options_.qualityArms;
    s.view = rendering::viewModeFromName(options_.viewMode).value_or(rendering::ViewMode::Full); // ADR-2206
    // ADR-521: and the warm-up, for the same reason. See RenderSettings::particleWarmUpFrames.
    s.particleWarmUpFrames = options_.particleWarmUpFrames;
    s.preRoll = !options_.noPreRoll; // ADR-2235
    s.resume = options_.resume;      // ADR-2701
    s.simCheckpointMb = options_.simCheckpointMb; // ADR-1119, for the same reason
    // `--tier` used to reach the interactive renderer and stop there, so `--render out --tier
    // realtime` -- the fast proof everyone wants before committing an hour to a sequence -- still
    // rendered at the offline tier. Exactly ADR-147's defect one flag over.
    if (!options_.qualityTier.empty()) {
        s.tier = options_.qualityTier;
    }
    if (!options_.renderLimits.empty()) {
        s.limits = options_.renderLimits; // ADR-186; validated with the rest of the settings
    }
    if (options_.renderWidth) s.width = *options_.renderWidth;
    if (options_.renderHeight) s.height = *options_.renderHeight;
    if (options_.offlineFps > 0.0 && options_.fpsGiven) s.fps = options_.offlineFps;
    if (options_.rangeStart) s.startSeconds = *options_.rangeStart;
    if (options_.rangeEnd) s.endSeconds = *options_.rangeEnd;
    if (options_.codec) s.codec = *options_.codec;
    if (options_.quality) s.quality = *options_.quality;
    applyAskedSupersample(s, options_.supersample);
    if (options_.aovs) s.aovs = *options_.aovs;
    if (!options_.postStages.empty()) s.postStages = options_.postStages;
    s.camera = options_.camera; // ADR-2231
    return s;
}

Result<void> Application::openAny(const std::filesystem::path& path) {
    // A history that describes a world that is gone is worse than no history: pressing undo would
    // try to restore nodes into a scene that never had them, and the labels would describe edits to
    // somebody else's project (ADR-092). The nodes the commands were holding go with it, and the new
    // project is clean because it is exactly as it was stored (ADR-092, ADR-440).
    // ADR-2271: but only once the document has gone. A failed open leaves the project as it was, and
    // its undo history with it.
    return openThenClearHistory(
        *engine_, edits_,
        [&]() -> Result<void> {
            if (world::isRecipeFile(path)) {
                return generateWorldFromRecipe(path);
            }
            return engine_->loadFile(path);
        },
        [this] {
            if (panel_ != nullptr) {
                panel_->editor.reset();
            }
        });
}

Result<void> Application::generateWorldFromRecipe(const std::filesystem::path& path) {
    auto world = composeFromRecipeFile(path);
    if (!world) {
        return std::unexpected(world.error());
    }
    // A recipe with no composition to land in gets one, so `--generate` alone is a complete
    // instruction rather than something that only works after a scene is already open.
    if (engine_->composition() == nullptr) {
        engine_->newComposition();
    }
    if (auto installed = installWorld(*engine_, *world); !installed) {
        return installed;
    }
    log::info("generate: '{}' from {} asset(s) -> {} layer(s)", world->recipe.world,
              world->assetsConsidered, world->composed.layers.size());
    return {};
}

int Application::runRenderToEnd(const std::filesystem::path& project, RenderSettings settings,
                                const std::string& label) {
    auto id = submitRenderJob(project, std::move(settings), 1);
    if (!id) {
        log::error("{}: {}", label, id.error().message);
        return 2;
    }
    // What `RenderJob::run` did, through the host: a frame per step, progress once a second. The host also waits
    // its turn on the machine's GPU lock (polled four times a second) -- under tools/gpu-lock.sh it is ours already.
    bool started = false;
    std::string lastPhase;
    auto lastLog = std::chrono::steady_clock::now();
    std::optional<api::JobRecord> record;
    for (;;) {
        (void)host_->stepJobs();
        record = studioJobs_->get(*id);
        if (!record || api::jobFinished(record->state)) {
            break;
        }
        started = started || record->state == api::JobState::Running;
        if (record->phase != lastPhase && record->phase.rfind("waiting for the GPU lock", 0) == 0) {
            log::info("{}: {}", label, record->phase);
        }
        lastPhase = record->phase;
        const auto now = std::chrono::steady_clock::now();
        if (started && job_ && std::chrono::duration<double>(now - lastLog).count() >= 1.0) {
            const auto p = job_->progress();
            log::info("render: {}/{} frames ({:.0f}%), {:.1f} fps, hash {:016x}", p.framesRendered, p.framesTotal,
                      p.fraction() * 100.0, p.renderFps, p.lastFrameHash);
            lastLog = now;
        }
        if (record->phase.rfind("waiting for the GPU lock", 0) == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
    }
    job_.reset();
    if (!record) {
        log::error("{}: the job's record is gone", label);
        return 7;
    }
    if (record->state == api::JobState::Succeeded) {
        return 0;
    }
    const std::string message = record->error ? record->error->message : std::string(api::jobStateName(record->state));
    log::error("{}: {}", label, message);
    if (!started) {
        return 2; // it never started: the project did not load, or the device or the renderer did not start
    }
    const std::uint64_t gpuErrors =
        record->result.is_object() ? record->result.value("gpuErrors", std::uint64_t{0}) : std::uint64_t{0};
    return gpuErrors == 0 ? 7 : 5;
}

// ---- ADR-2204: the view domain on Studio's viewport ---------------------------------------------------------------

api::ViewState Application::StudioViewHost::viewState() const {
    api::ViewState s;
    if (app_.renderer_ == nullptr) {
        return s;
    }
    s.mode = app_.renderer_->viewMode();
    s.reason = app_.viewReason_;
    s.declared = app_.renderer_->draftDeclarations();
    s.hidden = app_.renderer_->hiddenLayers();
    if (app_.engine_ != nullptr) {
        s.features = app_.renderer_->draftState(app_.engine_->scene());
        s.present = app_.renderer_->draftPresent(app_.engine_->scene());
    }
    const bool playing = app_.engine_ != nullptr && app_.engine_->isPlaying();
    s.clock = playing ? api::ViewClock::Running
              : app_.engine_ != nullptr && app_.engine_->timePolicy() == TimePolicy::StoppedFrozen
                  ? api::ViewClock::Frozen
                  : api::ViewClock::Ambient;
    return s;
}

std::optional<ai::ToolError> Application::StudioViewHost::setViewMode(const api::ViewRequest& request) {
    if (app_.renderer_ == nullptr) {
        ai::ToolError e;
        e.code = ai::ToolErrorCode::Unavailable;
        e.message = "the viewport has no renderer yet";
        e.recovery = "retry once the project is open";
        e.details = nlohmann::json{{"field", "view"}};
        return e;
    }
    if (auto refused = api::viewModeRefusal(app_.currentShowState(), request.mode, !request.hidden.empty())) {
        return refused;
    }
    app_.applyView(request, request.mode == rendering::ViewMode::Draft ? api::ViewReason::Requested
                                                                       : api::ViewReason::None);
    return std::nullopt;
}

std::optional<api::ViewportPose> Application::StudioViewHost::viewportCamera() const {
    if (app_.engine_ == nullptr) {
        return std::nullopt;
    }
    const CameraPose pose = app_.viewportPose();
    api::ViewportPose out;
    for (int i = 0; i < 3; ++i) {
        out.eye[i] = pose.eye[i];
        out.aim[i] = pose.target[i];
    }
    out.fovDegrees = glm::degrees(app_.engine_->scene().camera.fovYRadians);
    return out;
}

void Application::applyView(const api::ViewRequest& request, api::ViewReason reason) {
    const bool wasDraft = renderer_->viewMode() == rendering::ViewMode::Draft;
    rendering::DraftRequest draft;
    draft.mode = request.mode;
    draft.overrides = request.features; // the session's first: the first match wins
    draft.hidden = request.hidden;
    if (engine_ != nullptr) { // then the project's editor.draft block (ADR-2203)
        for (const auto& f : engine_->editorDraft().features) {
            draft.overrides.push_back(f);
        }
    }
    for (const std::string& why : renderer_->setDraft(draft)) {
        log::warn("view: {}", why);
    }
    viewReason_ = reason;
    ++heldFrameViewVersion_; // 114 D2: a new view or override is a new picture: the held frame lets go
    // The parked clock (ADR-2203's default: frozen). Only a parked transport is touched; playing is unchanged in
    // both modes. Leaving Draft restores the policy that was in force before it, from the parked time, no jump.
    if (engine_ != nullptr) {
        if (request.mode == rendering::ViewMode::Draft) {
            if (request.clock) {
                draftClock_ = *request.clock;
            } else if (!wasDraft) { // the project's choice, else frozen (ADR-2203)
                const auto& frozen = engine_->editorDraft().frozenClock;
                draftClock_ = !frozen || *frozen ? api::ViewClock::Frozen : api::ViewClock::Ambient;
            }
            if (!wasDraft) {
                policyBeforeDraft_ = engine_->timePolicy();
            }
            const TimePolicy want =
                draftClock_ == api::ViewClock::Frozen ? TimePolicy::StoppedFrozen : TimePolicy::StoppedAmbient;
            if (!engine_->isPlaying() && engine_->timePolicy() != want &&
                (engine_->timePolicy() == TimePolicy::StoppedFrozen ||
                 engine_->timePolicy() == TimePolicy::StoppedAmbient)) {
                (void)engine_->setTimePolicy(want);
            }
        } else if (wasDraft && policyBeforeDraft_) {
            if (engine_->timePolicy() != *policyBeforeDraft_) {
                (void)engine_->setTimePolicy(*policyBeforeDraft_);
            }
            policyBeforeDraft_.reset();
        }
    }
    log::info("view: {}{}", rendering::viewModeName(request.mode),
              reason == api::ViewReason::None ? "" : fmt::format(" ({})", api::viewReasonName(reason)));
}

std::string Application::allowLeftOut(const std::string& kind) {
    if (currentShowState().active) {
        return "stop the show first";
    }
    if (watching_ != nullptr) {
        return "a take is playing";
    }
    std::error_code ec;
    const std::filesystem::path scratch =
        std::filesystem::temp_directory_path(ec) / fmt::format("avgen-allow-{}.json", static_cast<long long>(::getpid()));
    const auto done = engine_->allowLeftOut(kind, scratch);
    std::filesystem::remove(scratch, ec);
    return done ? std::string() : done.error().message;
}

void Application::tryNewShaders() {
    if (!engine_->hasUntriedShaders() || context_ == nullptr || shaders_ == nullptr) {
        return;
    }
    engine_->tryShaders([this](const shaders::ShaderLayer& layer) {
        const rendering::ShaderProbeResult r = rendering::probeShaderLayer(*context_, *shaders_, layer);
        return r.passed ? std::string() : r.summary;
    });
}

void Application::enforceViewForShow() {
    if (renderer_ == nullptr ||
        (renderer_->viewMode() != rendering::ViewMode::Draft && renderer_->draft().hidden.empty())) {
        return;
    }
    const api::ViewReason forced = api::forcedViewReason(currentShowState());
    if (forced != api::ViewReason::None) {
        applyView(api::ViewRequest{}, forced); // Full, and the reason the badge shows
    }
}

api::ShowState Application::currentShowState() const {
    api::ShowFacts f;
    if (engine_ != nullptr) {
        f.transportPlaying = engine_->isPlaying();
        f.liveInput = engine_->hasLiveInput() || engine_->liveInputOn();
        f.hasAudio = engine_->hasAudio();
        f.looping = engine_->transport().loop().usable();
        f.durationSeconds = engine_->durationSeconds();
        f.positionSeconds = engine_->positionSeconds();
    }
    f.outputsOpen = outputs_.openCount();
    f.shareOpen = share_.isOpen();
    return api::showStateFor(f);
}

int Application::runQueue(const std::filesystem::path& queueFile) {
    std::ifstream in(queueFile);
    nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
    if (!doc.is_object() || doc.value("format", std::string()) != "avgen-render-queue" || !doc.contains("jobs") ||
        !doc["jobs"].is_array()) {
        log::error("'{}' is not a render queue (format 'avgen-render-queue' with a 'jobs' array)", queueFile.string());
        return 2;
    }
    const auto dir = std::filesystem::absolute(queueFile).parent_path();
    int failures = 0;
    int index = 0;
    for (const auto& jobJson : doc["jobs"]) {
        ++index;
        if (!jobJson.is_object() || !jobJson.contains("project")) {
            log::error("queue job {}: needs a 'project'", index);
            ++failures;
            continue;
        }
        std::filesystem::path project = jobJson["project"].get<std::string>();
        if (project.is_relative()) {
            project = dir / project;
        }
        // Settings: the project's, overridden by the job's "render" block, then by CLI flags.
        RenderSettings settings;
        {
            std::ifstream pin(project);
            nlohmann::json pdoc = nlohmann::json::parse(pin, nullptr, false);
            if (pdoc.is_object() && pdoc.contains("render")) {
                if (auto s = RenderSettings::fromJson(pdoc["render"])) settings = *s;
            }
        }
        if (jobJson.contains("render")) {
            auto merged = settings.toJson();
            merged.update(jobJson["render"]);
            auto s = RenderSettings::fromJson(merged);
            if (!s) {
                log::error("queue job {}: {}", index, s.error().message);
                ++failures;
                continue;
            }
            settings = *s;
        }
        if (options_.codec) settings.codec = *options_.codec;
        if (options_.quality) settings.quality = *options_.quality;
        applyAskedSupersample(settings, options_.supersample);
        if (options_.aovs) settings.aovs = *options_.aovs;
        if (!options_.postStages.empty()) settings.postStages = options_.postStages;
        if (options_.renderOutput) settings.output = *options_.renderOutput;
        settings.camera = options_.camera; // ADR-2231
        settings.normalisePattern();
        if (settings.outputPath.empty()) {
            settings.outputPath = package::shownName(project) + "_frames";
        }
        log::info("queue job {}/{}: {} -> {}", index, doc["jobs"].size(), project.filename().string(),
                  settings.outputPath.string());
        // ADR-2165: on Studio's host, one at a time, as before.
        if (runRenderToEnd(project, settings, fmt::format("queue job {}", index)) != 0) {
            ++failures;
        }
    }
    log::info("queue complete: {} job(s), {} failure(s)", index, failures);
    return failures == 0 ? 0 : 7;
}

void Application::installLiveRenderModes() {
    // ADR-233, live only: above two milliseconds a sky rebuild waits for the drag to stop. The
    // same number and the same reasoning as Engine::installController's procedural budget --
    // comfortably below a frame's share, comfortably above anything worth deferring. `runHeadless`
    // calls this only under `--live-frame`, so an offline render rebuilds whenever the hash moves, as it always did.
    renderer_->setInteractiveEnvironmentBudget(2.0);
    renderer_->setInteractivePipelineDeferral(true); // ADR-1805
    // ADR-1492, live only as well: the velocity target is computed only on frames something reads it (motion blur
    // open on the live level, an aux debug view). A render job has its own renderer and keeps it whatever.
    renderer_->setVelocityOnDemand(true);
    // ADR-1493 / ADR-1812: material programs compiled into every lit path, built on Dawn's workers when they change.
    renderer_->setCompiledMaterials(rendering::CompiledMaterialsMode::Async);
    // ADR-1070, live only as well: a sky the performance routes draws its background from the frame
    // and rebuilds its lighting at a capped rate, spread across frames.
    renderer_->setLiveSkyLighting({.enabled = options_.liveSkyRateHz > 0.0, .maxRateHz = options_.liveSkyRateHz});
}

int Application::runHeadless() {
    if (options_.liveProfile.enabled) {
        return runLiveProfileHeadless(); // ADR-1090
    }
    if (options_.queue) {
        return runQueue(*options_.queue);
    }
    if (options_.render) {
        // The offline engine builds its own renderer, so a debug view selected on the command line
        // never reaches it and the sequence comes out as the ordinary shaded frame. That is
        // defensible for a deliverable and indefensible in silence: a flag that is accepted,
        // validated, and then ignored is how somebody spends an afternoon studying a debug view
        // that was never drawn. (This warning lives here rather than beside the flag's own parsing
        // because that code runs only on the interactive path -- putting it there made it dead code
        // for precisely the case it is about.)
        if (!options_.debugTarget.empty()) {
            log::warn("--debug-target '{}' does not apply to --render: an offline sequence is drawn "
                      "by its own renderer and comes out shaded. Use --capture for a debug view.",
                      options_.debugTarget);
        }
        // The offline engine loads the project itself; without a project file, snapshot the
        // current session into a temporary one.
        std::filesystem::path projectFile = engine_->projectPath();
        if (projectFile.empty() || options_.audio || options_.scene || options_.composition || options_.environment ||
            !options_.shaders.empty()) {
            projectFile = std::filesystem::temp_directory_path() / "avgen_render_session.json";
            if (auto r = engine_->saveProject(projectFile); !r) {
                log::error("render: {}", r.error().message);
                return 2;
            }
        }
        // ADR-2165: through Studio's host, which creates the device when the job starts (this run made none).
        return runRenderToEnd(projectFile, renderSettingsFromOptions(), "render");
    }
    // ADR-2165: `--frames 0` draws no frames: what an --ai-script or --save-project run that renders nothing asks
    // for. Before, a headless run read 0 as "the default 120".
    if (options_.frames == 0) {
        if (options_.capture) {
            log::error("--capture needs at least one frame; --frames 0 draws none");
            return 2;
        }
        log::info("headless: --frames 0: no frames drawn");
        return 0;
    }
    const int frames = options_.frames > 0 ? options_.frames : 120;
    FixedStepClock clock(options_.offlineFps);
    // `--size` in points, as the window takes it. Headless ignored it and rendered 1280x720
    // whatever was asked for, which silently invalidated every headless measurement that varied
    // resolution: three sizes, one frame size, and a confident conclusion that the frame was not
    // fragment-bound. A benchmark that cannot set its own resolution is not a benchmark.
    const std::uint32_t w = std::max(options_.width, 16u);
    const std::uint32_t h = std::max(options_.height, 16u);
    if (auto r = renderer_->resize(w, h); !r) {
        log::error("resize: {}", r.error().message);
        return 2;
    }
    renderer_->setClusterStatsEnabled(options_.clusterStats);
    // ADR-1809: `--live-frame` measures the frame the live editor renders. Without it this is the offline frame: on
    // Rainbow World that rebuilt the procedural sky's lighting on most frames (6.3 ms of CPU, 37 ms GPU against 18 ms
    // live) and its own null A/B varied 18% between blocks -- right for an offline decision, wrong for a live one.
    if (options_.liveFrame) {
        installLiveRenderModes();
        if (!options_.liveAntialias.has_value()) {
            rendering::QualitySettings q = renderer_->qualitySettings();
            q.antialiasFloor = rendering::kLiveAntialiasFloor; // ADR-1024, as the live profiler does
            renderer_->setQualitySettings(q);
        }
        log::info("headless: --live-frame: measuring the LIVE frame (live sky schedule, velocity on demand, compiled "
                  "materials, pipeline deferral, live antialiasing); the live sky schedule reads a wall clock, so "
                  "frames are not bit-reproducible");
    } else {
        // ADR-1812: the offline frame draws its material programs compiled, as a render job does -- each frame waits
        // for its variant, so no block measures the interpreter by accident. `--ab interpreted` measures without.
        renderer_->setCompiledMaterials(rendering::CompiledMaterialsMode::Blocking);
        if (!options_.abArm.empty()) {
            log::info("headless: measuring the OFFLINE frame (the sky rebuilds whenever its hash moves); pass "
                      "--live-frame for a live decision");
        }
    }

    // ---- the run's schedule (ADR-113) ----------------------------------------------------------
    //
    // One block is one arm, measured once. An ordinary run has a single block; an A/B has
    // 2 * `--ab-blocks` of them, alternating, so that a machine which drifts during the session
    // charges the drift to both arms instead of to the change. Both arms are in *this process* and
    // this session, because that is the only comparison the audit found to be valid: two recorded
    // Glowmere figures differ by 28% with nothing to explain it, so a number from another run --
    // however carefully taken -- is not a baseline.
    struct BenchBlock {
        std::string arm;
        rendering::SceneRenderer::PassToggles toggles;
        // ADR-117: an arm may change a quality *setting* rather than remove a pass. Carried per
        // block and re-applied at the top of every block, because a setting the renderer keeps is
        // state and the SYM-TERRAIN-1 investigation produced four wrong attributions from a probe
        // that measured state it had established only once.
        rendering::QualitySettings quality;
        bool baseline = false;
    };
    const rendering::SceneRenderer::PassToggles baseToggles = renderer_->passToggles();
    const rendering::QualitySettings baseQuality = renderer_->qualitySettings();
    std::vector<BenchBlock> schedule;
    if (!options_.abArm.empty()) {
        rendering::SceneRenderer::PassToggles armToggles = baseToggles;
        rendering::QualitySettings armQuality = baseQuality;
        // `--ab none` is the null A/B: both arms are the baseline, so the difference it reports is
        // the harness measuring itself. It is the only honest way to state this mode's noise floor
        // -- the 2%/4% constants were calibrated from five separate *runs*, and a within-process
        // interleaved block is a different measurement with a different floor. A null A/B that
        // reports "A RESULT" is a broken harness, whatever it says about any real arm.
        const bool isQualityArm = rendering::SceneRenderer::setQualityArm(armQuality, options_.abArm);
        if (options_.abArm != "none" && !isQualityArm &&
            !rendering::SceneRenderer::setPassArm(armToggles, options_.abArm, false)) {
            log::error("--ab: unknown phase '{}' (one of: none,{},{})", options_.abArm,
                       rendering::SceneRenderer::passArmNames(),
                       rendering::SceneRenderer::qualityArmNames());
            return 2;
        }
        const std::string armLabel = isQualityArm ? options_.abArm : "no-" + options_.abArm;
        // Counterbalanced: the arm order alternates between blocks (ADR-181).
        //
        // Interleaving alone is not enough, and this harness had the defect it exists to prevent.
        // Running baseline-then-arm in every block means the arm *always* pays for whatever the
        // machine did during that block -- thermal drift, a background process waking, the GPU
        // clocking down -- so drift enters the delta as a **bias** rather than as noise, and
        // averaging more blocks converges on the wrong answer instead of the right one. It is not
        // hypothetical: a fixed-order interleaved measurement of six mushrooms reported that
        // *hiding* them made the frame 2.3 ms slower.
        //
        // Alternating means each arm runs first as often as it runs second, so first-position and
        // second-position effects cancel in the mean instead of accumulating in one arm.
        for (int b = 0; b < options_.abBlocks; ++b) {
            const BenchBlock base{"baseline", baseToggles, baseQuality, true};
            const BenchBlock armed{armLabel, armToggles, armQuality, false};
            if ((b % 2) == 0) {
                schedule.push_back(base);
                schedule.push_back(armed);
            } else {
                schedule.push_back(armed);
                schedule.push_back(base);
            }
        }
        if (isQualityArm) {
            log::info("A/B: {} pair(s) of baseline vs quality arm '{}' -- {} -- interleaved, {} frames "
                      "each; a difference below {:.0f}% GPU or {:.0f}% wall is not a result",
                      options_.abBlocks, options_.abArm,
                      rendering::SceneRenderer::qualityArmDescription(options_.abArm), frames,
                      rendering::kGpuNoiseFloorPercent, rendering::kWallNoiseFloorPercent);
        } else {
            log::info("A/B: {} pair(s) of baseline vs '{}' disabled, interleaved, {} frames each; "
                      "a difference below {:.0f}% GPU or {:.0f}% wall is not a result",
                      options_.abBlocks, options_.abArm, frames, rendering::kGpuNoiseFloorPercent,
                      rendering::kWallNoiseFloorPercent);
        }
    } else {
        schedule.push_back({options_.disablePasses.empty() ? "baseline" : "disabled:" + options_.disablePasses,
                            baseToggles, baseQuality, true});
    }

    // The conditions every record in this run shares. One session id per process is what makes the
    // "same session or no comparison" rule checkable by a reader of the file rather than a
    // convention somebody has to remember.
    rendering::BenchmarkConditions shared;
    shared.scene = options_.composition  ? options_.composition->string()
                   : options_.project    ? options_.project->string()
                   : options_.scene      ? options_.scene->string()
                   : options_.example    ? *options_.example
                                         : "";
    shared.sceneKind = options_.composition ? "composition" : options_.project ? "project" : "scene";
    shared.width = w;
    shared.height = h;
    shared.qualityTier = options_.qualityTier.empty() ? "default" : options_.qualityTier;
    shared.gitRevision = api::version().revision;
    shared.gitDirty = api::version().dirty;
    shared.buildType = api::version().buildType;
    shared.backend = context_->capabilities().backendName;
    // The GPU the numbers were taken on. Two adapters are two machines as far as a frame time is
    // concerned, whatever else the conditions say.
    shared.platform = context_->capabilities().adapterName;
    shared.offlineFps = options_.offlineFps;
    shared.clusterStats = options_.clusterStats;
    shared.frame = options_.liveFrame ? "live" : "offline"; // ADR-1809
    {
        const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
        std::tm local{};
        ::localtime_r(&now, &local);
        char stamp[32] = {};
        std::strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%S", &local);
        shared.startedAt = stamp;
        // Process-unique without needing a UUID library: the start second plus the pid. Two runs
        // cannot collide; the blocks of one run cannot differ, which is what the rule needs.
        shared.sessionId = fmt::format("{}-{}", stamp, static_cast<long long>(::getpid()));
    }

    std::vector<rendering::BenchmarkRecord> records;
    std::vector<rendering::AbBlock> baselineBlocks;
    std::vector<rendering::AbBlock> armBlocks;
    FrameTime time{};
    std::uint64_t lastHash = 0;
    for (std::size_t blockIndex = 0; blockIndex < schedule.size(); ++blockIndex) {
        const BenchBlock& block = schedule[blockIndex];
        renderer_->setPassToggles(block.toggles);
        // Re-established per block, not once: an arm that measures state has to put the state back
        // before every measurement or it is measuring whatever the previous block left behind.
        renderer_->setQualitySettings(block.quality);
        // Every block renders the same frame range from the same start, or the arms are not being
        // compared on the same work: a scene whose second 2 differs from its second 0 would put
        // the difference between two blocks into the difference between two arms.
        // `--range a:` moves that start off zero, so a benchmark can measure the shot the change is
        // about rather than whatever the timeline opens on -- the multicam opens fifty metres up,
        // where nothing near the ground is in reach. Still one start for every block.
        clock.restartAt(options_.rangeStart.value_or(0.0));
        // ...and the engine with it. Restarting only the clock started the control layer -- scene states, the
        // macros their presets set, every integrating route (a flying camera's path position) -- from scratch at
        // the range's start, so `--range 130:` measured the opening's camera at second 130 (found by THE RIFT's arc
        // benchmark: seven arc points, one camera). A seek replays them (ADR-870/1168), as a render's does.
        engine_->seekSeconds(options_.rangeStart.value_or(0.0));
        renderer_->resetTemporalHistory();
        if (schedule.size() > 1) {
            log::info("--- block {}/{}: arm '{}' ---", blockIndex + 1, schedule.size(), block.arm);
        }
        // Per-frame wall clock, reported as a median at the end. The benchmark used to be the whole
        // process under /usr/bin/time divided by the frame count, which charges the scene build to
        // the frames: eleven scatter layers take two seconds longer to load than none, and over a
        // hundred frames that is twenty milliseconds a frame of glTF decode masquerading as draw
        // cost. A median also ignores the handful of frames a concurrent build steals, which an
        // average cannot.
        std::vector<double> frameMs;
        frameMs.reserve(static_cast<std::size_t>(frames));
        // Per-pass GPU time, per frame, keyed by the timeline's label. Reported as a median at the
        // end next to the frame median, because one frame's sample of a 0.066 ms-resolution counter
        // says very little and a hundred of them say what the pass costs.
        std::vector<std::pair<std::string, std::vector<double>>> passMs;
        std::vector<double> gpuFrameMs;
        gpuFrameMs.reserve(static_cast<std::size_t>(frames));
        // The workload each frame was given, kept per frame so the record's counters can be medians
        // over the same window the timings came from rather than one frame's snapshot of a number
        // that moves (an indirect draw's instance count lands a frame or three late).
        std::vector<rendering::RenderStats> frameStats;
        frameStats.reserve(static_cast<std::size_t>(frames));
        for (int i = 0; i < frames; ++i) {
            if (options_.liveFrame && blockIndex == 0 && i == 1) {
                // ADR-1812: the live frame builds its compiled material programs on Dawn's workers; the first frame
                // asked for them. Wait here, as the live profile's pre-warm does, so no block measures the
                // interpreter while a variant is in flight (the frames before this one are inside the warm-up trim).
                const auto waitStart = std::chrono::steady_clock::now();
                while (renderer_->compiledMaterialsPending() > 0 &&
                       std::chrono::steady_clock::now() - waitStart < std::chrono::minutes(10)) {
                    context_->processEvents();
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                log::info("headless: --live-frame: compiled material programs {} after {:.1f} s",
                          renderer_->compiledMaterialsActive() ? "ready" : "not active",
                          std::chrono::duration<double>(std::chrono::steady_clock::now() - waitStart).count());
            }
            const auto frameStart = std::chrono::steady_clock::now();
            // ADR-1090: cleared per frame as the live loop does. Without it the `cpu(update)` line below printed the
            // stages' running totals since the process started, not the frame's.
            probe2::frame().clear();
            time = engine_->tick(clock);
            const std::uint64_t discontinuity = engine_->transport().discontinuityRevision();
            if (discontinuity != lastTransportDiscontinuity_) {
                renderer_->resetTemporalHistory();
                lastTransportDiscontinuity_ = discontinuity;
            }
            // The scene rebuild is CPU work that scales with the size of the world rather than with
            // what is on screen, and nothing measured it: a world scene with the camera turned to
            // face empty sky spends 12-14 ms on the GPU and 21 ms of wall clock, and the difference
            // was invisible. See docs/performance.md.
            const auto updateStart = std::chrono::steady_clock::now();
            engine_->setViewport(w, h);
            engine_->update(time);
            lastEngineUpdateMs_ =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - updateStart).count();
            // The AI control plane's queue, drained here for the same reason the live loop drains it
            // (ADR-094): this is the thread that owns engine state, so it is the thread tool bodies
            // run on. A headless run that never pumped would leave a task submitted during the loop
            // waiting for a service that never came -- which is the exact shape of the bug this
            // repository keeps shipping, so it is drained even though nothing in the offline path
            // submits one today.
            if (ai_) {
                ai_->pump();
            }
            tryNewShaders(); // ADR-3500
            // Debug drawing (ADR-031): build this frame's inspection geometry from the World window's
            // options; an empty set costs nothing.
            {
                // Not guarded on the panel any more: a headless render has no panel, and "the
                // overlays only exist in the editor" is what made them unreachable to every
                // diagnosis done from a rendered frame.
                const rendering::DebugViewOptions& options = debugOptions();
                renderer_->setDebugDepthTest(options.depthTest);
                const rendering::ProceduralLodLevels lodLevels =
                rendering::readProceduralLodLevels(renderer_->procedurals(), engine_->scene(), options);
                rendering::buildDebugGeometry(renderer_->debugDraw(), engine_->scene(), options, time.renderTime,
                                              nullptr, &lodLevels, renderer_->shadows().views());
                if (const scene::Composition* crowdHost = engine_->composition()) {
                    rendering::buildCrowdDebug(renderer_->debugDraw(), options, crowdHost->crowdDebugPoints(),
                                               crowdHost->crowdDebugColors()); // ADR-2228
                rendering::buildCrowdDebug(renderer_->debugDraw(), options, crowdHost->navDebugPoints(),
                                           crowdHost->navDebugColors()); // ADR-2221: the navmesh's edges
                }
            }
            const rendering::ShaderFrameInputs shaderInputs{&engine_->shaderLayers(),
                                                            engine_->hasFrame() ? &engine_->latestFrame() : nullptr,
                                                            engine_->barPhase(), &engine_->waveform()};
            // Pixels are only pulled back on the frames something reads them: the captured frame, or
            // every frame when debug logging wants a determinism hash. The rest render and submit and
            // stop there, as the live path does.
            const bool wantPixels = options_.logLevel <= log::Level::Debug ||
                                    (options_.capture && i == frames - 1);
            std::optional<gpu::Image8> image;
            if (wantPixels) {
                auto rendered = renderer_->renderToImage(engine_->scene(), time, w, h, &shaderInputs);
                if (!rendered) {
                    log::error("render: {}", rendered.error().message);
                    return 2;
                }
                image = std::move(*rendered);
            } else if (auto r = renderer_->renderFrame(engine_->scene(), time, w, h, &shaderInputs); !r) {
                log::error("render: {}", r.error().message);
                return 2;
            }
            // The determinism hash is a full scan of the frame and scales with its area: at 2880x1800
            // it was a fifth of the wall time of every headless run, which is a fifth of every
            // performance measurement taken with one. It exists to diff two runs frame by frame, so it
            // is computed when someone is actually looking -- debug logging, or the captured frame.
            if (image) {
                lastHash = gpu::hashImage(*image);
                log::debug("offline frame {:4d} hash={:016x}", i, lastHash);
            }
            frameMs.push_back(
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - frameStart).count());
            {
                // Sum this frame's passes by label first: several passes share one (two cascades, a
                // bloom pyramid), and it is the phase's total that a workload A/B moves.
                std::vector<std::pair<std::string, double>> frameLabels;
                for (const auto& entry : renderer_->timeline().passes()) {
                    auto it = std::find_if(frameLabels.begin(), frameLabels.end(),
                                           [&](const auto& e) { return e.first == entry.label; });
                    if (it == frameLabels.end()) {
                        frameLabels.emplace_back(entry.label, entry.ms);
                    } else {
                        it->second += entry.ms;
                    }
                }
                for (const auto& [label, ms] : frameLabels) {
                    auto it = std::find_if(passMs.begin(), passMs.end(),
                                           [&](const auto& e) { return e.first == label; });
                    if (it == passMs.end()) {
                        passMs.emplace_back(label, std::vector<double>{ms});
                    } else {
                        it->second.push_back(ms);
                    }
                }
                if (renderer_->stats().gpuFrameMs >= 0.0) {
                    gpuFrameMs.push_back(renderer_->stats().gpuFrameMs);
                }
                // The whole counter set, per frame. Copied rather than summarised here so the
                // record's medians are taken over exactly the window its timings are.
                frameStats.push_back(renderer_->stats());
            }
            if (i % 30 == 0 || i == frames - 1) {
                const auto& f = engine_->latestFrame();
                // The headline parameters differ per scene kind; a missing one reads as 0.
                auto valueOf = [&](const char* a, const char* b) {
                    if (const auto* p = engine_->params().find(a)) return p->finalComponent(0);
                    if (const auto* p = engine_->params().find(b)) return p->finalComponent(0);
                    return 0.0f;
                };
                log::info("offline frame {:4d} t={:7.3f}s bass={:.2f} mid={:.2f} treble={:.2f} rms={:.2f} onset={} scale={:.3f} "
                          "emissive={:.2f} gpu={:.2f}ms hash={:016x}",
                          i, time.renderTime, f.bands[0], f.bands[2], f.bands[4], f.rms, f.onset ? 1 : 0,
                          valueOf("orb/scale", "root/scale"), valueOf("orb/emissive", "material/emissiveBoost"),
                          renderer_->stats().gpuFrameMs, lastHash);
                // Where the frame went. Every pass in the frame marks one GPU timestamp on a single
                // timeline at its end (gpu/frame_timeline.hpp), so what is printed here is the
                // interval from the previous pass's end to this one's: the passes partition the
                // frame and sum to it. The old per-pass begin/end pairs did not -- a pass behind a
                // heavy one absorbed the drain of everything still in flight, and the volumetric
                // pass reported 39.4 ms of a 46 ms frame for 5.4 ms of work.
                const auto& st = renderer_->stats();
                {
                    // Passes in submission order, summed per label, printed largest first.
                    std::vector<std::pair<std::string, double>> byLabel;
                    for (const auto& entry : renderer_->timeline().passes()) {
                        auto it = std::find_if(byLabel.begin(), byLabel.end(),
                                               [&](const auto& p) { return p.first == entry.label; });
                        if (it == byLabel.end()) {
                            byLabel.emplace_back(entry.label, entry.ms);
                        } else {
                            it->second += entry.ms;
                        }
                    }
                    std::stable_sort(byLabel.begin(), byLabel.end(),
                                     [](const auto& a, const auto& b) { return a.second > b.second; });
                    std::string breakdown;
                    double sum = 0.0;
                    for (const auto& [label, ms] : byLabel) {
                        breakdown += fmt::format(" {}={:.2f}", label, ms);
                        sum += ms;
                    }
                    log::info("             gpu {:.2f} ms over {} passes (sum {:.2f}):{}", st.gpuFrameMs,
                              st.gpuPasses, sum, breakdown);
                    // The same passes in submission order, for when the question is which pass a
                    // bubble landed on rather than which phase is expensive.
                    std::string ordered;
                    for (const auto& entry : renderer_->timeline().passes()) {
                        ordered += fmt::format(" {}={:.3f}", entry.label, entry.ms);
                    }
                    log::debug("             in order:{}", ordered);
                    if (renderer_->timeline().unwritten() > 0) {
                        log::debug("             {} pass timestamp(s) the driver did not write (an empty "
                                   "render pass); their cost folds into the pass after them",
                                   renderer_->timeline().unwritten());
                    }
                }
                // `instances=Av/Bc/T` carries its own total, because A + B is *not* the world: it covers
                // only the objects whose cull pass ran, and it counts the renderer's instance records
                // rather than the composer's per-layer placement log, which excludes terrain chunks and
                // hero nodes. Without the denominator the two invite being compared, and a benchmark
                // pass duly reported "101,822 culled against 99,515 placed" as a defect when both
                // numbers were right and measuring different things.
                log::info("             draws={} (indirect {}, empty {}, skipped {}) shadowDraws={} "
                          "cascades={}/{} spots={} dispatches={} tris={} instances={}v/{}c/{} lod={}/{}/{}/{} "
                          "particles={}sys/{}cap/{}emit cpu(proc)={:.2f}ms cpu(scene)={:.2f}ms",
                          st.drawCalls, st.indirectDraws, st.emptyDraws, st.skippedDraws, st.shadowDraws,
                          st.shadows.cascades, st.shadows.views, st.shadows.spots, st.computeDispatches,
                          st.triangles, st.visibleInstances, st.culledInstances,
                          st.visibleInstances + st.culledInstances, st.lodCounts[0], st.lodCounts[1],
                          st.lodCounts[2], st.lodCounts[3], st.particles.systems, st.particles.capacity,
                          st.particles.emittedThisFrame, st.procedural.cpuUpdateMs, lastEngineUpdateMs_);
                // Where the CPU frame went, by stage, in the *headless* loop.
                //
                // These numbers already existed: `probe2` has recorded them since the
                // ui-responsiveness investigation and `--profile-cpu` prints them -- but only from
                // the live editor, so every diagnosis done from a headless run has been blind to
                // them. That is how a scene whose GPU frame is 19 ms and whose CPU frame is 200 ms
                // came to be reported as a 19 ms scene: the one number that was printed was the one
                // that was fine.
                //
                // `controller` is `Composition::update` -- the scene evaluation, including any
                // flatten. `meshUp`/`texUp` carry their pass counts as well as their times, because
                // "the upload spiked" is a correlation and "it re-created 45 buffers" is an
                // attribution.
                {
                    const probe2::Frame& pr = probe2::frame();
                    log::info("             cpu(update): control={:.2f} signals={:.2f} modulation={:.2f} "
                              "controller={:.2f} other={:.2f} | meshUp={:.2f}ms/{}pass/{}buf "
                              "texUp={:.2f}ms/{} env={:.2f} analysisCatchup={:.2f} sightlines={}/{:.0f}m",
                              pr.updControlMs, pr.updSignalsMs, pr.updModulationMs, pr.updControllerMs,
                              pr.updOtherMs, pr.meshUploadMs, pr.meshUploadPasses, pr.meshesUploaded,
                              pr.textureUploadMs, pr.texturesUploaded, pr.environmentMs,
                              pr.analysisCatchupMs, pr.sightlines, pr.sightlineMetres);
                }
                // The workload each measured phase was actually given. Without these an A/B that edits
                // a scene cannot prove its two arms differ, and "no effect" reads exactly like a run
                // whose edit never applied.
                // ADR-351: the entity LOD line, printed only when a scene actually has a chain. A
                // diagnostic that prints "entityLod: 0 of 0" on every frame of every scene that
                // does not use the feature is a line people learn to skip past.
                // ADR-2116: what posing the skinned cast cost, beside what drawing it cost. Printed only
                // when the scene has rigs, so a crowd A/B reads its CPU and GPU halves off one frame.
                if (const scene::Composition* comp = engine_->composition();
                    comp != nullptr && comp->rigStats().rigs > 0) {
                    const scene::RigStats& rs = comp->rigStats();
                    log::info("             rigs: {} posed {} rate-limited {} culled {} joints {} "
                              "(shared {}) cpu {:.2f} ms | skinned draws {} palettes {} (shared slices {}, upload {} KB)",
                              rs.rigs, rs.posed, rs.rateLimited, rs.culled, rs.joints, rs.shared, rs.cpuMs,
                              st.skinning.draws, st.skinning.rigs, st.skinning.sharedSlices,
                              st.skinning.uploadBytes / 1024);
                }
                if (st.entityLod.drawables > 0) {
                    log::info("             entityLod: {}/{} demoted, tris {} -> {} ({:.1f}% of LOD0), "
                              "rungs {}/{}/{}/{}/{}, changed {} held {}",
                              st.entityLod.demoted, st.entityLod.drawables,
                              st.entityLod.sourceTriangles, st.entityLod.drawnTriangles,
                              100.0 * static_cast<double>(st.entityLod.ratio()), st.entityLod.rungs[0],
                              st.entityLod.rungs[1], st.entityLod.rungs[2], st.entityLod.rungs[3],
                              st.entityLod.rungs[4], st.entityLod.changed, st.entityLod.held);
                }
                log::info("             workload: volumeSteps={} volumeTarget={}x{} "
                          "media={}+{}dropped fogShadow={}steps cascades={} shadowRes={} aoTarget={}x{} "
                          "aoSlices={}x{} shadowMask={}x{}/{}L postPasses={} bloomLevels={} "
                          "sdf={}ray/{}mesh simGrids={} "
                          "transient={} wind={}obj plants={}/{}awake ({} examined, {} slot writes)",
                          st.volume.steps, st.volume.marchWidth, st.volume.marchHeight,
                          st.volume.media, st.volume.mediaDropped, st.volume.shadowSteps,
                          st.shadows.cascades, st.shadows.resolution, st.ao.width,
                          st.ao.height, st.ao.slices, st.ao.steps, st.shadowMask.width, st.shadowMask.height,
                          st.shadowMask.lights, st.post.passes, st.post.bloomLevels,
                          st.sdf.raymarchObjects, st.sdf.meshObjects, st.simulation.grids,
                          st.transientTextures, st.procedural.windObjects, st.procedural.simActive,
                          st.procedural.simAwake, st.procedural.simExamined, st.procedural.simSlotWrites);
            }
            if (options_.capture && i == frames - 1 && image) {
                if (auto r = writeCapture(*image, *options_.capture); !r) {
                    log::error("capture: {}", r.error().message);
                    return 4;
                }
                log::info("captured frame {} to {}", i, options_.capture->string());
            }
        }
        // The first frames build pipelines, meshes and shadow maps, and the empty-LOD suppression
        // has not settled; they are not what a steady frame costs. Drop them when there are enough
        // left. An A/B block gets the same treatment: switching an arm invalidates pipelines too.
        const std::size_t warmup = frameMs.size() > 24 ? 12 : 0;
        const auto steadyOf = [&](const std::vector<double>& v) {
            return v.size() > warmup
                       ? std::vector<double>(v.begin() + static_cast<std::ptrdiff_t>(warmup), v.end())
                       : std::vector<double>{};
        };
        rendering::BenchmarkRecord record;
        record.conditions = shared;
        record.conditions.arm = block.arm;
        record.conditions.framesRendered = static_cast<int>(frameMs.size());
        record.conditions.warmupFrames = static_cast<int>(warmup);
        record.conditions.measuredFrames = static_cast<int>(steadyOf(frameMs).size());
        {
            const scene::Camera& camera = engine_->scene().camera;
            record.conditions.camera = camera.name;
            for (int c = 0; c < 3; ++c) {
                record.conditions.cameraPosition[c] = camera.position[c];
                record.conditions.cameraTarget[c] = camera.target[c];
            }
            record.conditions.fovYDegrees = camera.effectiveFovY() * 180.0 / std::numbers::pi;
        }
        record.wallMs = rendering::describe(steadyOf(frameMs));
        record.gpuMs = rendering::describe(steadyOf(gpuFrameMs));
        {
            // The CPU frame, distributed like the other two. Taken from the same per-frame stats
            // the counters come from, so its window is exactly theirs.
            std::vector<double> cpuMs;
            cpuMs.reserve(frameStats.size());
            for (const auto& fs : frameStats) {
                cpuMs.push_back(fs.cpu.totalMs);
            }
            record.cpuMs = rendering::describe(steadyOf(cpuMs));
        }
        // The distribution, in full. The harness used to report median/p10/p90/min, which cannot
        // see a stutter at all: a hundred 10 ms frames with one 100 ms frame among them has a p99
        // of 10 ms. The 1% low is the mean of the slowest 1% of frames and is a *different number*
        // from p99 -- see rendering/render_stats.hpp, where the two definitions are written down.
        if (record.wallMs.valid()) {
            const rendering::Distribution& d = record.wallMs;
            log::info("frame wall clock over {} steady frames: median {:.2f} ms  p10 {:.2f}  p90 {:.2f}  min {:.2f}",
                      d.count, d.p50, d.p10, d.p90, d.min);
            log::info("             wall p95 {:.2f}  p99 {:.2f}  max {:.2f}  1%low {:.2f}  0.1%low {:.2f}  "
                      "var {:.3f} ms^2 (sd {:.2f})",
                      d.p95, d.p99, d.max, d.low1Percent, d.low01Percent, d.variance, d.stddev);
        }
        if (record.cpuMs.valid()) {
            const rendering::Distribution& d = record.cpuMs;
            log::info("             cpu  p50 {:.2f}  p90 {:.2f}  p99 {:.2f}  max {:.2f}  1%low {:.2f}",
                      d.p50, d.p90, d.p99, d.max, d.low1Percent);
        }
        if (record.gpuMs.valid()) {
            const rendering::Distribution& d = record.gpuMs;
            log::info("             gpu  p50 {:.2f}  p90 {:.2f}  p95 {:.2f}  p99 {:.2f}  max {:.2f}  "
                      "1%low {:.2f}  0.1%low {:.2f}  var {:.3f} ms^2",
                      d.p50, d.p90, d.p95, d.p99, d.max, d.low1Percent, d.low01Percent, d.variance);
        }
        // The GPU frame's passes, as medians over the same steady window. The passes partition the
        // frame (each is the interval between two consecutive pass ends on one timeline), so the
        // medians very nearly sum to the frame median and a phase's number responds to its own
        // workload. Sorted by cost: the top line is what to attack.
        {
            for (const auto& [label, samples] : passMs) {
                const rendering::Distribution d = rendering::describe(steadyOf(samples));
                if (d.valid()) {
                    record.passMedianMs.push_back(gpu::TimelineInterval{label, d.p50});
                }
            }
            std::stable_sort(record.passMedianMs.begin(), record.passMedianMs.end(),
                             [](const auto& a, const auto& b) { return a.ms > b.ms; });
            std::string breakdown;
            double sum = 0.0;
            for (const auto& pass : record.passMedianMs) {
                breakdown += fmt::format(" {}={:.2f}", pass.label, pass.ms);
                sum += pass.ms;
            }
            log::info("gpu frame median {:.2f} ms; pass medians (sum {:.2f}):{}",
                      record.gpuMs.valid() ? record.gpuMs.p50 : -1.0, sum, breakdown);
        }
        // ADR-1002: the SDF march's sampled step statistics, medians over the same steady window.
        {
            const std::size_t first = std::min(warmup, frameStats.size());
            std::vector<double> avg;
            std::vector<double> mx;
            std::vector<double> hit;
            std::vector<double> exhausted;
            for (std::size_t f = first; f < frameStats.size(); ++f) {
                const rendering::SdfStats& s = frameStats[f].sdf;
                if (s.raymarchObjects > 0 && s.sampledRays > 0) {
                    avg.push_back(s.avgSteps);
                    mx.push_back(static_cast<double>(s.maxSteps));
                    hit.push_back(s.hitRatio);
                    exhausted.push_back(s.exhaustedRatio);
                }
            }
            if (!avg.empty()) {
                const auto median = [](std::vector<double>& v) {
                    std::sort(v.begin(), v.end());
                    return v[v.size() / 2];
                };
                log::info("sdf march (median of {} frames): steps avg {:.1f} max {:.0f}  hit {:.1f}%  "
                          "out of steps {:.1f}%",
                          avg.size(), median(avg), median(mx), 100.0 * median(hit), 100.0 * median(exhausted));
            }
        }
        // The workload the timings were taken over, and the CPU stage split, both as medians over
        // the same window. `varied` says whether any counter moved: when it did not, these are
        // exact for every measured frame rather than a summary of several values.
        {
            const std::size_t first = std::min(warmup, frameStats.size());
            const auto medianOfStat = [&](auto pick) {
                std::vector<double> v;
                v.reserve(frameStats.size() - first);
                for (std::size_t f = first; f < frameStats.size(); ++f) {
                    v.push_back(static_cast<double>(pick(frameStats[f])));
                }
                if (v.empty()) {
                    return 0.0;
                }
                if (std::adjacent_find(v.begin(), v.end(), std::not_equal_to<>()) != v.end()) {
                    record.counters.varied = true;
                }
                std::sort(v.begin(), v.end());
                return v[v.size() / 2];
            };
            using RS = rendering::RenderStats;
            record.counters.draws = medianOfStat([](const RS& s) { return s.drawCalls; });
            record.counters.shadowDraws = medianOfStat([](const RS& s) { return s.shadowDraws; });
            record.counters.triangles = medianOfStat([](const RS& s) { return s.triangles; });
            record.counters.logicalTriangles =
                medianOfStat([](const RS& s) { return s.geometry.logicalTriangles; });
            record.counters.visibleInstances = medianOfStat([](const RS& s) { return s.visibleInstances; });
            record.counters.culledInstances = medianOfStat([](const RS& s) { return s.culledInstances; });
            for (int l = 0; l < 4; ++l) {
                record.counters.lod[l] = medianOfStat([l](const RS& s) { return s.lodCounts[l]; });
            }
            record.counters.shadowCasters = medianOfStat([](const RS& s) { return s.shadowCasters; });
            record.counters.lights = medianOfStat([](const RS& s) { return s.shadedLights; });
            record.counters.directionalLights = medianOfStat([](const RS& s) { return s.directionalLights; });
            record.counters.uniformPathLights = medianOfStat([](const RS& s) { return s.lights; });
            record.counters.clusteredLights = medianOfStat([](const RS& s) { return s.clusteredLights; });
            record.counters.particleSystems = medianOfStat([](const RS& s) { return s.particles.systems; });
            record.counters.particleCapacity = medianOfStat([](const RS& s) { return s.particles.capacity; });
            record.counters.particlesEmitted =
                medianOfStat([](const RS& s) { return s.particles.emittedThisFrame; });
            record.counters.particleAnchors = medianOfStat([](const RS& s) { return s.particles.anchors; });
            record.counters.transientTextures = medianOfStat([](const RS& s) { return s.transientTextures; });
            record.counters.entities = medianOfStat([](const RS& s) { return s.entities; });
            record.counters.computeDispatches = medianOfStat([](const RS& s) { return s.computeDispatches; });
            record.counters.gpuPasses = medianOfStat([](const RS& s) { return s.gpuPasses; });
            record.cpuMedian.uploadsMs = medianOfStat([](const RS& s) { return s.cpu.uploadsMs; });
            record.cpuMedian.lightsMs = medianOfStat([](const RS& s) { return s.cpu.lightsMs; });
            record.cpuMedian.objectsMs = medianOfStat([](const RS& s) { return s.cpu.objectsMs; });
            record.cpuMedian.fieldsMs = medianOfStat([](const RS& s) { return s.cpu.fieldsMs; });
            record.cpuMedian.simulationMs = medianOfStat([](const RS& s) { return s.cpu.simulationMs; });
            record.cpuMedian.particlesMs = medianOfStat([](const RS& s) { return s.cpu.particlesMs; });
            record.cpuMedian.proceduralMs = medianOfStat([](const RS& s) { return s.cpu.proceduralMs; });
            record.cpuMedian.sdfMs = medianOfStat([](const RS& s) { return s.cpu.sdfMs; });
            record.cpuMedian.shadowEncodeMs = medianOfStat([](const RS& s) { return s.cpu.shadowEncodeMs; });
            record.cpuMedian.backgroundEncodeMs =
                medianOfStat([](const RS& s) { return s.cpu.backgroundEncodeMs; });
            record.cpuMedian.depthEncodeMs = medianOfStat([](const RS& s) { return s.cpu.depthEncodeMs; });
            record.cpuMedian.sceneEncodeMs = medianOfStat([](const RS& s) { return s.cpu.sceneEncodeMs; });
            record.cpuMedian.volumeEncodeMs = medianOfStat([](const RS& s) { return s.cpu.volumeEncodeMs; });
            record.cpuMedian.postEncodeMs = medianOfStat([](const RS& s) { return s.cpu.postEncodeMs; });
            record.cpuMedian.tonemapEncodeMs = medianOfStat([](const RS& s) { return s.cpu.tonemapEncodeMs; });
            record.cpuMedian.finishMs = medianOfStat([](const RS& s) { return s.cpu.finishMs; });
            record.cpuMedian.submitMs = medianOfStat([](const RS& s) { return s.cpu.submitMs; });
            // The offline path blocks here waiting for the GPU, so this is usually most of the CPU
            // frame and is what stops anyone reading a 21 ms CPU frame as CPU-bound work.
            record.cpuMedian.queueWaitMs = medianOfStat([](const RS& s) { return s.cpu.queueWaitMs; });
            record.cpuMedian.totalMs = medianOfStat([](const RS& s) { return s.cpu.totalMs; });
            // Occupancy is a property of one camera position, so the last measured frame's grid is
            // reported rather than an average over a moving camera, which would describe no camera.
            if (!frameStats.empty() && frameStats.back().haveClusters) {
                record.clusters = frameStats.back().clusters;
                record.haveClusters = true;
                const rendering::ClusterOccupancy& o = record.clusters;
                log::info("cluster occupancy ({} froxels, {} local lights, cap {}): "
                          "min {} p50 {} p90 {} p99 {} max {} mean {:.2f}; empty {} ({:.1f}%), "
                          "overflowed {} ({:.2f}%), lights dropped by the cap {}",
                          o.clusters, o.lights, o.cap, o.min, o.p50, o.p90, o.p99, o.max, o.mean,
                          o.empty, o.clusters > 0 ? 100.0 * o.empty / o.clusters : 0.0, o.overflowed,
                          o.clusters > 0 ? 100.0 * o.overflowed / o.clusters : 0.0, o.dropped);
            }
        }
        rendering::AbBlock abBlock;
        abBlock.wallMs = record.wallMs;
        abBlock.gpuMs = record.gpuMs;
        (block.baseline ? baselineBlocks : armBlocks).push_back(abBlock);
        records.push_back(std::move(record));
    }
    // Restore whatever the run was configured with, so nothing after this point sees an A/B arm.
    renderer_->setPassToggles(baseToggles);

    // ---- the paired result (ADR-113) -----------------------------------------------------------
    rendering::AbSummary ab;
    if (!options_.abArm.empty()) {
        // The arm's own name, not "no-<name>": a quality arm is not a removal, and a summary line
        // that calls `shadowrange` "no-shadowrange" reads as the opposite of what was measured.
        ab = rendering::compareArms(schedule.size() > 1 ? schedule[1].arm : options_.abArm, baselineBlocks,
                                    armBlocks);
        const auto report = [&](const char* clock_, const rendering::PairedDelta& d,
                                const rendering::DriftCheck& drift) {
            // The drift check runs before the verdict, because a voided run has no verdict to
            // report (ADR-181). Counterbalancing removes drift's bias; only this detects its size.
            const bool voided = drift.voids(d.deltaMs);
            log::info("A/B {} : baseline {:.2f} ms, arm {:.2f} ms, delta {:+.2f} ms ({:+.2f}%); "
                      "noise floor {:.2f}% -> {}",
                      clock_, d.baselineMs, d.armMs, d.deltaMs, d.deltaPercent, d.noiseFloorPercent,
                      voided ? "VOID: the machine drifted further than the effect"
                      : d.isResult() ? (d.deltaMs > 0.0 ? "A RESULT: the arm is faster"
                                                        : "A RESULT: the arm is slower")
                                     : "NOT A RESULT: inside the noise");
            if (!drift.measurable()) {
                log::info("A/B {} drift: not checked -- {} baseline block(s); --ab-blocks 2 or more "
                          "is what makes the check possible",
                          clock_, drift.samples);
            } else {
                log::info("A/B {} drift: baseline {:.2f} ms in the first half of the run, {:.2f} ms "
                          "in the second ({:+.2f} ms, {:+.2f}%){}",
                          clock_, drift.firstHalfMs, drift.secondHalfMs, drift.driftMs,
                          drift.driftPercent,
                          voided ? " -- larger than the effect, so this run measured two machines "
                                   "rather than two arms"
                                 : " -- the machine held still");
            }
            // Which component set the floor, on the line where the verdict is read (ADR-148). A
            // difference rejected by the calibrated constant and one rejected because this
            // session's *arm* wobbled are different findings with different next steps, and the
            // floor alone cannot tell them apart.
            log::info("A/B {} : floor components -- calibrated {:.2f}%, baseline blocks {:.2f}%, "
                      "arm blocks {:.2f}%, per-pair deltas {:.2f}%",
                      clock_, d.calibratedFloorPercent, d.baselineSpreadPercent, d.armSpreadPercent,
                      d.deltaSpreadPercent);
        };
        if (ab.blocks == 0) {
            log::warn("A/B: no completed pair, so no comparison");
        } else {
            log::info("A/B over {} pair(s) of '{}': baseline blocks varied by {:.2f}% GPU / {:.2f}% wall",
                      ab.blocks, ab.arm, ab.gpuSpreadPercent, ab.wallSpreadPercent);
            report("gpu ", ab.gpu, ab.gpuDrift);
            report("wall", ab.wall, ab.wallDrift);
            std::string perBlock;
            for (std::size_t b = 0; b < ab.gpuBlockDeltaMs.size(); ++b) {
                perBlock += fmt::format(" pair{}={:+.2f}", b + 1, ab.gpuBlockDeltaMs[b]);
            }
            // Printed because a headline delta that two pairs disagree about is not one result, it
            // is two measurements of a machine that moved.
            log::info("A/B per-pair gpu delta ms:{}", perBlock);
        }
    }
    if (options_.benchJson) {
        const std::string json = rendering::benchmarkJson(records, ab.blocks > 0 ? &ab : nullptr);
        std::ofstream out(*options_.benchJson, std::ios::binary);
        if (!out) {
            log::error("--bench-json: cannot write {}", options_.benchJson->string());
            return 4;
        }
        out << json;
        log::info("benchmark record written to {} ({} block(s))", options_.benchJson->string(),
                  records.size());
    }
    log::info("headless run complete: {} block(s) of {} frames at {} fps; GPU errors: {}",
              schedule.size(), frames, options_.offlineFps, context_->errorCount());
    return context_->errorCount() == 0 ? 0 : 5;
}

} // namespace avgen::app

namespace avgen::app {

// ---- ADR-1026: the Live panel's projection ---------------------------------------------------------------------

namespace {
std::vector<ProjectionDisplay> connectedProjectionDisplays() {
    std::vector<ProjectionDisplay> out;
    for (const auto& d : platform::Window::displays()) {
        out.push_back({.index = d.index, .name = d.name, .width = d.width, .height = d.height, .primary = d.primary});
    }
    return out;
}
} // namespace

void Application::startProjection() {
    if (panel_ == nullptr || !context_ || !shaders_) {
        return;
    }
    // ADR-1088: the open project, as it is. No project is swapped in and no input is switched on: a
    // general audiovisual engine projects what it is showing. (A `sonic.live` project turns its own live
    // input on when it loads, ADR-1025; the Live panel's Scene list opens any live scene, ADR-1341.)
    if (projection_.start() == Projection::Action::OpenWindow) {
        openProjectionWindow();
        // ADR-3459: the logo's clock starts with the window there. A measured run has no opening, and its transport
        // starts at once.
        if (projection_.active() && !options_.liveProfile.enabled) {
            opening_.begin(openingFacts(), settings_.projection.showLogo);
            coverProjection();
        }
        // ADR-1342: a live scene's camera and timeline move only while the transport plays, so Start projection
        // also starts it: one step, not two. Its transport is endless, so it plays until Stop projection. One that
        // plays already is left alone.
        playWithScene_ = engine_ != nullptr && engine_->projectIsLive() && !engine_->isPlaying();
        if (!opening_.running()) {
            startWithScene();
        }
    }
}

void Application::startWithScene() {
    if (std::exchange(playWithScene_, false) && engine_ != nullptr && !engine_->isPlaying()) {
        playOnStartProjection(*engine_);
    }
    if (std::exchange(recordWithScene_, false)) {
        toggleRecording();
    }
}

ShowOpening::Facts Application::openingFacts() const {
    ShowOpening::Facts f;
    f.now = platform::OpeningLayer::now();
    const gpu::PipelineCompileProgress built = gpu::pipelineCompileProgress();
    f.begun = built.started;
    f.ended = built.landed;
    if (renderer_ != nullptr) {
        f.missing = std::max(renderer_->compiledMaterialsPending(), renderer_->sdfs().pendingCompiles()) +
                    renderer_->onDemandPipelinesPending();
    }
    f.frameMs = lastFrameCostMs_;
    return f;
}

void Application::coverProjection() {
    Output* out = outputs_.find(kProjectionOutputName);
    if (out == nullptr || !out->open()) {
        return;
    }
    if (!opening_.running()) {
        if (const platform::OpeningLayer* layer = out->opening(); layer != nullptr) {
            const platform::OpeningLayer::Counts c = layer->counts();
            log::info("projection opening: {} pictures, {} late, longest gap {:.1f} ms, longest drawing {:.1f} ms", c.drawn,
                      c.late, c.longestGapMs, c.longestDrawMs);
            out->setOpening(nullptr);
        }
        return;
    }
    if (out->opening() == nullptr) { // the window is new: the start, or the projection moved
        out->setOpening(platform::OpeningLayer::create(out->window()->metalLayer(), opening_.logo(), opening_.beganAt()));
    }
    if (platform::OpeningLayer* layer = out->opening(); layer != nullptr) {
        layer->resize(out->pixelWidth(), out->pixelHeight());
        if (opening_.phase() == ShowOpening::Phase::Arriving) {
            layer->arrive(opening_.logoGoesAt(), opening_.sceneComesAt());
        }
    }
}

void Application::serviceOpening() {
    if (!projection_.active() && opening_.running()) {
        opening_.stop(); // stopped, closed or unplugged
        playWithScene_ = recordWithScene_ = false;
    }
    opening_.update(openingFacts());
    if (opening_.takeSceneStarts()) {
        const ShowOpening::View v = opening_.view();
        log::info("projection: the scene comes after {:.1f} s{}", opening_.sceneComesAt() - opening_.beganAt(),
                  v.warning ? ". " + v.text : std::string());
        startWithScene();
    }
    coverProjection();
}

wgpu::Texture Application::openingPicture() {
    if (!opening_.running() || !finalTexture_) {
        if (openingMix_ != nullptr && !opening_.running()) {
            openingMix_.reset();
        }
        return nullptr;
    }
    const Output* projection = outputs_.find(kProjectionOutputName);
    const bool covered = projection != nullptr && projection->opening() != nullptr;
    if (!share_.isOpen() && outputs_.openCount() <= (covered ? 1u : 0u)) {
        return nullptr; // every output has the opening already
    }
    if (openingMix_ == nullptr) {
        openingMix_ = std::make_unique<rendering::OpeningMix>(*context_, *shaders_);
    }
    const double now = platform::OpeningLayer::now();
    auto mixed = openingMix_->draw(finalTexture_, {.seconds = now - opening_.beganAt(),
                                                   .keep = opening_.logo() ? core::openingLogoKeep(now - opening_.logoGoesAt()) : 0.0,
                                                   .shown = core::openingSceneShown(now - opening_.sceneComesAt())});
    if (!mixed) {
        log::warn("projection opening: {}", mixed.error().message);
        return nullptr;
    }
    return *mixed;
}

void Application::stopProjection() {
    opening_.stop();
    playWithScene_ = recordWithScene_ = false;
    if (projection_.stop() == Projection::Action::CloseWindow) {
        outputs_.remove(kProjectionOutputName);
        log::info("projection stopped");
        // ADR-1342: ...and Stop projection stops it (a live project only; any other keeps its transport).
        // ADR-3343: not inside a show, which goes on without the window.
        if (engine_ != nullptr && engine_->projectIsLive() && !(store_ != nullptr && store_->show.performanceMode)) {
            engine_->stop();
        }
    }
}

void Application::toggleRecording() {
    if (engine_ == nullptr || store_ == nullptr) {
        return;
    }
    if (takes_ == nullptr) {
        takes_ = std::make_unique<TakeControl>(*engine_);
    }
    if (takes_->recording()) {
        takes_->stop();
        return;
    }
    if (!store_->show.performanceMode) {
        return;
    }
    // ADR-3459: under the logo it is only asked for, and starts with the scene. Pressed again, it is taken back.
    if (opening_.running() && !opening_.sceneCame()) {
        recordWithScene_ = !recordWithScene_;
        return;
    }
    if (auto r = takes_->start(); !r) {
        log::warn("record: {}", r.error().message);
    }
}

ui::workspace::RecordFacts Application::recordFacts() {
    ui::workspace::RecordFacts f;
    if (engine_ == nullptr) {
        return f;
    }
    if (takes_ == nullptr) {
        takes_ = std::make_unique<TakeControl>(*engine_);
    }
    f.recording = takes_->recording();
    f.noSound = f.recording ? !takes_->hasAudio() : !engine_->hasLiveInput();
    if (!f.recording) {
        f.refusal = takes_->refusal();
        f.notice = recordWithScene_ ? std::string("Recording starts with the scene") : takes_->notice();
        return f;
    }
    f.countIn = takes_->countIn();
    f.status = fmt::format("{}, {:.0f} MB, {:.1f} GB free", take::takeTimeText(takes_->seconds()),
                           static_cast<double>(takes_->bytes()) / 1.0e6,
                           static_cast<double>(takes_->freeBytes()) / 1.0e9);
    if (const auto rms = engine_->signals().find("audio.rms")) {
        f.level = engine_->signals().value(*rms);
    }
    return f;
}

std::filesystem::path Application::takesFolder() const {
    const std::filesystem::path project = engine_ != nullptr ? engine_->projectPath() : std::filesystem::path();
    return project.empty() ? std::filesystem::path() : project.parent_path() / "takes";
}

ui::workspace::TakesView Application::takesList() {
    const std::filesystem::path folder = takesFolder();
    // A take keeps recording through a switch of project, in the folder of the one it began in.
    const std::string busy = takes_ != nullptr && takes_->recording() && takes_->directory().parent_path() == folder
                                 ? takes_->directory().filename().string()
                                 : std::string();
    // Beside a show nothing is mended: a cut take can be hours of sound to read.
    return takesShelf_.view(folder, busy, std::chrono::steady_clock::now(), !showInProgress());
}

// Why no take can be played now, whether or not a show is on.
std::string Application::takePlayRefusal() const {
    if (engine_ == nullptr || store_ == nullptr || watching_ != nullptr) {
        return "A take is already playing";
    }
    if (takes_ != nullptr && takes_->recording()) {
        return "Stop recording first";
    }
    if (store_->agents.writer() != nullptr) {
        return "Wait for the request to finish";
    }
    if (pendingOpen_ || engine_->savePending()) {
        return "Wait for the project to finish opening or saving";
    }
    return {};
}

std::string Application::playTake(const std::string& name) {
    if (const std::string why = takePlayRefusal(); !why.empty()) {
        return why;
    }
    if (store_->show.performanceMode) {
        return "Leave Perform first";
    }
    const std::filesystem::path takeDir = takesFolder() / name;
    watchingClosedInput_ = engine_->hasLiveInput();
    if (watchingClosedInput_) {
        engine_->stopAudioInput(); // ADR-3336: live and recorded input never mix
    }
    auto started = TakePlayback::start(*engine_, takeDir);
    if (!started) {
        const std::string why = started.error().message;
        stopTakePlayback(); // the input comes back
        followTakeReload();
        return why;
    }
    watching_ = std::move(*started);
    watchProblem_.clear();
    followTakeReload();
    (void)store_->setWorkspace(ui::shell::WorkspaceId::Advanced); // where the picture is
    return {};
}

void Application::followTakeReload() {
    if (engine_ == nullptr || store_ == nullptr) {
        return;
    }
    const std::uint64_t generation = engine_->projectGeneration();
    if (auto overlays = projectSwitch_.observe(generation)) {
        resetProjectViewState(std::move(*overlays), false, true);
        if (renderer_ != nullptr) {
            renderer_->resetTemporalHistory();
        }
    }
    store_->adoptEngineGeneration(generation);
    if (autosaver_ != nullptr) {
        autosaver_->adopt();
    }
}

void Application::serviceTakePlayback() {
    if (watching_ == nullptr) {
        return;
    }
    if (!watching_->service()) {
        watchProblem_ = watching_->problem();
        stopTakePlayback();
        return;
    }
    followTakeReload(); // a switch of project, mid-take
}

void Application::stopTakePlayback() {
    watching_.reset(); // the project as it was
    followTakeReload();
    if (std::exchange(watchingClosedInput_, false) && engine_ != nullptr) {
        if (auto r = openAudioInput(settings_.live.audioInput); !r) {
            watchProblem_ = "Live input did not come back: " + r.error().message;
            log::warn("take: live input '{}': {}", settings_.live.audioInput, r.error().message);
        }
    }
    if (!watchProblem_.empty() && panel_ != nullptr) {
        panel_->setStatus(std::exchange(watchProblem_, {}));
    }
}

// The one thing that can be pressed while a take plays: nothing else edits or opens anything under it.
void Application::drawTakePlayback() {
    constexpr const char* kTitle = "Playing take###take.playing";
    if (watching_ == nullptr) {
        return;
    }
    if (!ImGui::IsPopupOpen(kTitle)) {
        ImGui::OpenPopup(kTitle);
    }
    const ImGuiViewport* view = ImGui::GetMainViewport();
    ui::kit::pushDialogLook(0.0f);
    ImGui::SetNextWindowPos(ImVec2(view->WorkPos.x + view->WorkSize.x * 0.5f, view->WorkPos.y + 48.0f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(ui::kit::metrics().cardPad, ui::kit::metrics().cardPad)); // a bar
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f)); // the picture is what is watched
    bool stopped = false;
    const bool open = ImGui::BeginPopupModal(kTitle, nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar |
                                                                  ImGuiWindowFlags_NoMove);
    ImGui::PopStyleVar();
    ui::kit::popDialogLook();
    if (open) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(fmt::format("Playing {}  {} / {}{}", watching_->name(),
                                           take::takeTimeText(watching_->seconds()),
                                           take::takeTimeText(watching_->length()),
                                           watching_->hasSound() ? "" : "  No sound")
                                   .c_str());
        ImGui::SameLine();
        stopped = ui::kit::button("Stop###take.stop", {.icon = ui::kit::icon::kStop});
        if (stopped) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor();
    if (stopped) {
        stopTakePlayback();
    }
}

void Application::serviceTakes() {
    if (engine_ == nullptr) {
        return;
    }
    const int presses = engine_->control().takeRecordToggles();
    if (presses % 2 != 0) {
        toggleRecording();
    }
    recordWithScene_ = recordWithScene_ && store_ != nullptr && store_->show.performanceMode;
    if (takes_ == nullptr || !takes_->recording()) {
        return;
    }
    // Leaving Perform, or anything else that ends the show, ends the take and keeps it.
    if (store_ == nullptr || !store_->show.performanceMode) {
        takes_->stop();
        return;
    }
    takes_->service();
}

void Application::openProjectionWindow() {
    projectionDisplays_ = connectedProjectionDisplays();
    projectionLastScan_ = std::chrono::steady_clock::now();
    // ADR-1090: a live profile sizes the window to its output (never written to the settings file).
    AppSettings::Projection projection = settings_.projection;
    if (projectionWidthOverride_ > 0 && projectionHeightOverride_ > 0) {
        projection.windowWidth = projectionWidthOverride_;
        projection.windowHeight = projectionHeightOverride_;
        projection.fullscreen = false;
    }
    const OutputDesc desc = makeProjectionOutput(projection, projectionDisplays_);
    const ProjectionDisplayChoice choice = chooseProjectionDisplay(projectionDisplays_, settings_.projection.display);
    outputs_.remove(kProjectionOutputName);
    auto added = outputs_.add(desc);
    if (!added) {
        projection_.opened(false, {}, added.error().message);
        return;
    }
    (*added)->projection = true;
    // Errors land in each output's lastError; a project output failing is not the projection's business.
    static_cast<void>(outputs_.open(*context_, *shaders_));
    const Output* out = outputs_.find(kProjectionOutputName);
    if (out == nullptr || !out->open()) {
        const std::string error = out != nullptr ? out->lastError : std::string("the output was not added");
        outputs_.remove(kProjectionOutputName);
        projection_.opened(false, {}, error);
        log::warn("projection: {}", error);
        return;
    }
    projection_.opened(true, choice.name, {});
    coverProjection(); // before anything of the scene is in the window
    log::info("projection open on {} ({}): {}x{} px{}{}", choice.name.empty() ? "the default display" : choice.name,
              desc.display, out->pixelWidth(), out->pixelHeight(), desc.fullscreen ? ", fullscreen" : ", windowed",
              choice.fellBack ? fmt::format(" ('{}' is not connected)", settings_.projection.display) : "");
}

void Application::serviceProjection() {
    if (panel_ == nullptr) {
        return;
    }
    if (options_.startProjection) {
        options_.startProjection = false;
        startProjection();
    }
    const auto now = std::chrono::steady_clock::now();
    if (projection_.active() && now - projectionLastScan_ > std::chrono::seconds(1)) {
        projectionDisplays_ = connectedProjectionDisplays();
        projectionLastScan_ = now;
    }
    Projection::Observed observed;
    {
        const Output* out = outputs_.find(kProjectionOutputName);
        observed.windowOpen = out != nullptr && out->open();
    }
    observed.displays = projectionDisplays_;
    switch (projection_.update(observed)) {
    case Projection::Action::OpenWindow:
        openProjectionWindow();
        break;
    case Projection::Action::CloseWindow:
        outputs_.remove(kProjectionOutputName);
        log::info("projection: {}", projection_.message());
        break;
    default:
        break;
    }
    // The picture's shape against the window's, every frame: the canvas and the window both resize.
    Output* out = outputs_.find(kProjectionOutputName);
    if (out != nullptr && out->open()) {
        out->desc.mapping = projectionMapping(settings_.projection.scaling, renderWidth_, renderHeight_,
                                              out->pixelWidth(), out->pixelHeight());
    }
    auto& view = panel_->projection;
    view.active = projection_.active();
    view.display = projection_.displayName();
    view.slow = out != nullptr && out->open() && out->pacer.interval() > 1;
    if (out != nullptr && out->open()) {
        view.status = fmt::format("Projecting on {}: {}x{} px, the picture {}x{}. Esc in that window, or Stop, ends it.",
                                  projection_.displayName().empty() ? "the default display" : projection_.displayName(),
                                  out->pixelWidth(), out->pixelHeight(), renderWidth_, renderHeight_);
        // ADR-1089: said in words when it is happening, because it is visible in the projection.
        if (out->pacer.interval() > 1) {
            view.status += fmt::format(" The projection window is slow to take frames ({:.0f} ms), so it shows every "
                                       "{} frame and the show keeps its pace.",
                                       out->pacer.lastAcquireMs(),
                                       out->pacer.interval() == 2 ? std::string("2nd") : fmt::format("{}th", out->pacer.interval()));
        }
    } else {
        view.status = projection_.message();
    }
}

// ---- ADR-1080..1085: the live quality ladder ----------------------------------------------------------------------

std::optional<LiveQualityLevel> Application::livePinnedQuality() const {
    return options_.liveQuality.given ? options_.liveQuality.pinned : settings_.liveQualityPinned;
}

std::optional<QualityProfile> Application::liveQualityProfile() const {
    // ADR-1099: `--live-profile --quality <profile>` for the run, else the project's `live.profile`.
    if (options_.liveProfile.enabled) {
        if (const auto p = qualityProfileFromToken(options_.liveProfile.quality)) {
            return p;
        }
    }
    return engine_ != nullptr ? engine_->liveSettings().profile : std::nullopt;
}

InteractiveResolutionSettings Application::liveQualitySettings() const {
    InteractiveResolutionSettings rs = autoResolution_.settings(); // the law's constants stay as they are
    // ADR-1360: the run's flag, else the Live panel's Target -- for every scene. (ADR-1100's project target, which
    // silently outranked the panel in Astral Forge Live, Digital Mosh Live and THE RIFT LIVE, is gone.)
    const LiveProjectSettings& project = engine_ != nullptr ? engine_->liveSettings() : LiveProjectSettings{};
    const int targetFps = options_.liveTargetFps > 0 ? options_.liveTargetFps : settings_.liveTargetFps;
    const LiveBudget budget = liveBudget(targetFps);
    // ADR-1105: a ladder from the project's priority, when it names one.
    rs.ladder.reset();
    if (!project.priority.empty()) {
        std::string error;
        rs.ladder = ladderFromPriority(project.priority, error);
    }
    // ADR-1103: the project's hard minimum.
    rs.lowestLevel = project.minimumLevel ? static_cast<std::size_t>(*project.minimumLevel) : kLiveQualityLevels - 1;
    rs.enabled = !livePinnedQuality().has_value();
    rs.targetFps = budget.targetFps;
    rs.budgetMs = budget.qualityBudgetMs;
    rs.strategy = engine_ != nullptr ? engine_->liveQualityStrategy() : LiveQualityStrategy::Balanced;
    rs.scaleFloor = std::clamp(options_.adaptiveFloor > 0.0f ? options_.adaptiveFloor : settings_.adaptiveCanvasFloor,
                               kLiveScaleFloorMin, 1.0f);
    return rs;
}

// ---- ADR-3062: a project opens at a rung its first frames can run at ----------------------------------------------------
void Application::startLiveQualityForProject() {
    liveRungProject_ = engine_ != nullptr && !engine_->projectPath().empty()
                           ? std::filesystem::absolute(engine_->projectPath()).lexically_normal().string()
                           : std::string();
    static const bool off = std::getenv("AVGEN_SAFE_RUNG_OFF") != nullptr; // the A/B arm: open at Ultra, as before
    const std::size_t rung = off ? 0 : liveOpeningRung(settings_.live.lastRung, liveRungProject_);
    autoResolution_.startAt(rung);
    liveRungRemembered_ = rung;
    liveRungSeen_ = autoResolution_.rung();
    liveRungSettledFrames_ = 0;
    appliedLiveQuality_.valid = false; // applied by the next serviceLiveQuality, before this frame renders
    const std::string project = liveRungProject_.empty() ? std::string("(untitled)") : liveRungProject_;
    if (const auto pinned = livePinnedQuality()) {
        log::info("live quality: '{}' opens pinned at {}", project, liveQualityLevelName(*pinned));
        return;
    }
    log::info("live quality: '{}' opens at {} ({}) and climbs from there", project,
              liveQualityLevelName(static_cast<LiveQualityLevel>(autoResolution_.rung())),
              off ? "AVGEN_SAFE_RUNG_OFF" : settings_.live.lastRung.contains(liveRungProject_) ? "where it last settled here"
                                                                                                : "the default for a first open");
}

// The rung a project holds for ten seconds of drawn frames is where its next open starts. Not while pinned (the person's
// choice, not a measurement) and not for an untitled project (nothing to key it on).
void Application::rememberLiveRung() {
    if (liveRungProject_.empty() || livePinnedQuality().has_value() || !autoResolution_.settings().enabled) {
        return;
    }
    // Held this long since the last move: counted here, restarting on every move.
    if (autoResolution_.rung() != liveRungSeen_) {
        liveRungSeen_ = autoResolution_.rung();
        liveRungSettledFrames_ = 0;
    }
    if (autoResolution_.rung() == liveRungRemembered_) {
        return;
    }
    constexpr int kSettledFrames = 600;
    if (++liveRungSettledFrames_ < kSettledFrames) {
        return;
    }
    liveRungRemembered_ = autoResolution_.rung();
    liveRungSettledFrames_ = 0;
    settings_.live.lastRung[liveRungProject_] = liveRungRemembered_;
    saveSettings();
    log::info("live quality: '{}' settled at {}; its next open starts there", liveRungProject_,
              liveQualityLevelName(static_cast<LiveQualityLevel>(liveRungRemembered_)));
}

// ---- ADR-3061: a live frame the GPU did not run -----------------------------------------------------------------------
void Application::serviceLiveFrameCheck() {
    if (liveFrameCheck_ == nullptr) {
        return;
    }
    const gpu::LiveFrameCheck::Report report = liveFrameCheck_->poll();
    const bool stopped = std::exchange(liveWorkStopped_, false); // taken whatever the report says: one drop per stop
    if (report.notRun == 0 && !stopped) {
        return;
    }
    // A hang discards a buffer; the ladder goes to its lowest level at once, so if the GPU is still taking the process's
    // work the next frames are the cheapest it can draw.
    if (!livePinnedQuality()) {
        const std::size_t lowest = std::min(autoResolution_.settings().lowestLevel, kLiveQualityLevels - 1);
        if (autoResolution_.rung() < lowest) {
            autoResolution_.startAt(lowest);
            appliedLiveQuality_.valid = false;
            log::warn("live quality: the GPU did not run a frame; dropped to {} at once",
                      liveQualityLevelName(static_cast<LiveQualityLevel>(lowest)));
        }
    }
    // After a second discarded buffer macOS ignores every later submission from the process (ADR-2701): nothing
    // in-process brings drawing back, and the window shows whatever half-drawn frame it last had. Say so, once, in a
    // system alert -- drawn by macOS, not by the GPU queue that has stopped -- and offer to save first.
    constexpr std::uint64_t kStoppedFrames = 30;
    if (liveGpuFailureShown_ || liveFrameCheck_->stats().consecutiveNotRun < kStoppedFrames) {
        return;
    }
    liveGpuFailureShown_ = true;
    log::error("[gpu] the GPU has not run the last {} live frames: macOS is ignoring this process's GPU work, and AV Gen "
               "has to be restarted to draw again",
               liveFrameCheck_->stats().consecutiveNotRun);
    if (options_.frames >= 0 || !options_.uiScript.empty() || options_.captureUi || window_ == nullptr) {
        return; // a scripted or measured run: the log and the exit code (5) say it
    }
    const bool canSave = engine_ != nullptr && !engine_->projectPath().empty() && engine_->revisions().dirty();
    const SDL_MessageBoxButtonData saveQuit{SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Save and Quit"};
    const bool dirty = engine_ != nullptr && engine_->revisions().dirty();
    const SDL_MessageBoxButtonData quit{canSave ? 0u : SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 2,
                                        dirty ? "Quit Without Saving" : "Quit"};
    const SDL_MessageBoxButtonData keep{SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Keep Open"};
    std::vector<SDL_MessageBoxButtonData> buttons;
    if (canSave) {
        buttons.push_back(saveQuit);
    }
    buttons.push_back(quit);
    buttons.push_back(keep);
    SDL_MessageBoxData box{};
    box.flags = SDL_MESSAGEBOX_ERROR;
    box.window = window_->handle();
    box.title = "The GPU stopped drawing AV Gen";
    box.message = "macOS stopped running AV Gen's GPU work after a frame took too long, so the window can no longer "
                  "update. Quit and open AV Gen again to keep working.";
    box.numbuttons = static_cast<int>(buttons.size());
    box.buttons = buttons.data();
    int chosen = 0;
    if (!SDL_ShowMessageBox(&box, &chosen)) {
        return;
    }
    if (chosen == 1) {
        saveProjectTo(engine_->projectPath());
        quitting_ = true;
    } else if (chosen == 2) {
        quitting_ = true;
    }
}

void Application::serviceLiveQuality() {
    // The Settings and Live panels write the settings straight through and a project load changes the
    // hint, so there is no hook to set a dirty bit in and the honest thing is to compare -- the same
    // shape and reason as `serviceLayoutStore`. Without it a choice would do nothing until the next
    // launch, the class of defect ADR-225 is about.
    const InteractiveResolutionSettings want = liveQualitySettings();
    const InteractiveResolutionSettings& have = autoResolution_.settings();
    if (want.enabled != have.enabled || want.budgetMs != have.budgetMs || want.strategy != have.strategy ||
        want.scaleFloor != have.scaleFloor || want.ladder != have.ladder || want.lowestLevel != have.lowestLevel) {
        autoResolution_.configure(want);
        const auto pinned = livePinnedQuality();
        log::info("live quality: {} (target {:.0f} fps, GPU budget {:.2f} ms, lowest scale {:.2f}x, {})",
                  pinned ? fmt::format("pinned at {}", liveQualityLevelName(*pinned)) : std::string("automatic"),
                  want.targetFps, want.budgetMs, static_cast<double>(want.scaleFloor),
                  liveQualityStrategyLabel(want.strategy));
    }
    if (renderWidth_ == 0 || renderHeight_ == 0) {
        return;
    }
    if (!haveLiveQualityBase_) {
        // Ultra is the tier exactly as the run configured it (tier, quality arms): captured once, before
        // any rung has touched a field the ladder owns.
        liveTierBase_ = renderer_->qualitySettings();
        haveLiveQualityBase_ = true;
        liveSettingsRevisionApplied_ = ~0ull;
    }
    // ADR-1099/1100: the profile and the project's ceilings sit between the tier and the ladder. Recomputed when the
    // project's live block (or the run's profile) changes, and the level re-applied on top.
    const std::optional<QualityProfile> profile = liveQualityProfile();
    if (liveSettingsRevisionApplied_ != engine_->liveSettingsRevision() || liveProfileApplied_ != profile) {
        rendering::QualitySettings base = liveTierBase_;
        if (profile) {
            base = applyQualityProfile(base, *profile);
        }
        if (engine_->liveSettings().overrides) {
            base = applyCeiling(base, *engine_->liveSettings().overrides);
        }
        liveQualityBase_ = base;
        liveSettingsRevisionApplied_ = engine_->liveSettingsRevision();
        liveProfileApplied_ = profile;
        appliedLiveQuality_.valid = false;
    }
    const auto pinned = livePinnedQuality();
    const std::size_t rung = pinned ? static_cast<std::size_t>(*pinned) : autoResolution_.rung();
    const AppliedLiveQuality now{true, rung, want.strategy, want.scaleFloor};
    const bool moved = !appliedLiveQuality_.valid || appliedLiveQuality_.rung != now.rung ||
                       appliedLiveQuality_.strategy != now.strategy || appliedLiveQuality_.scaleFloor != now.scaleFloor;
    if (moved) {
        const LiveQualityRung& r = autoResolution_.ladder()[rung];
        const rendering::QualitySettings q =
            applyLiveRung(renderer_->qualitySettings(), liveQualityBase_, r, want.scaleFloor);
        // ADR-1086: the whole cost of a transition on the CPU is this call (a render-target
        // reallocation when the scale moved; nothing at all when only an effect did), and the
        // history it invalidates is exactly the screen-space history `resize` resets.
        const auto start = std::chrono::steady_clock::now();
        renderer_->setQualitySettings(q);
        // ADR-1094: the draw-distance lever's CPU half (entity bands, rig rates) rides on the engine's detail limits.
        if (engine_->detailLimits().distanceScale != q.drawDistanceScale) {
            scene::DetailLimits limits = engine_->detailLimits();
            limits.distanceScale = q.drawDistanceScale;
            engine_->setDetailLimits(limits);
        }
        const double applyMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (appliedLiveQuality_.valid) {
            ++liveTransitions_;
        }
        appliedLiveQuality_ = now;
        log::info("live quality: {} ({}) -- scene {}x{} into {}x{} (scale {:.2f}); volumes {:.2f}x res {:.2f}x steps, "
                  "clouds {:.2f}x res {:.2f}x steps {:.2f}x light {} octaves, "
                  "motion blur {}, depth of field {}, cascades <= {}, shadow atlas {}{}; applied in {:.2f} ms",
                  liveQualityLevelName(r.level), liveQualityStrategyLabel(want.strategy), renderer_->stats().width,
                  renderer_->stats().height, renderWidth_, renderHeight_, static_cast<double>(q.renderScale),
                  static_cast<double>(q.volumeResolutionScale), static_cast<double>(q.volumeStepScale),
                  static_cast<double>(q.cloudResolutionScale), static_cast<double>(q.cloudStepScale), // ADR-2134
                  static_cast<double>(q.cloudLightStepScale), q.cloudErosionOctaves,
                  q.motionBlur ? "on" : "off", q.depthOfField ? "on" : "off", q.cascadeCount, q.shadowResolution,
                  q.softShadows ? "" : ", plain filtering", applyMs);
    }
    // ---- the Live panel's status (ADR-1087) ----
    auto& view = panel_->liveQuality;
    const LiveQualityRung& r = autoResolution_.ladder()[rung];
    view.profile = profile ? qualityProfileLabel(*profile) : "QUALITY";
    view.profileStated = engine_->liveSettings().profile.has_value();
    view.minimumLevel = liveQualityLevelName(static_cast<LiveQualityLevel>(want.lowestLevel));
    view.unsustainable = !pinned && autoResolution_.unsustainable();
    view.priority.clear();
    for (const auto& g : engine_->liveSettings().priority) {
        view.priority += (view.priority.empty() ? "" : ", ") + g;
    }
    view.reverts = autoResolution_.stats().reverts;
    view.overrides = engine_->liveSettings().overrides ? ceilingJsonText(*engine_->liveSettings().overrides) : std::string();
    view.quality = renderer_->qualitySettings();
    view.available = true;
    view.automatic = !pinned.has_value();
    view.level = liveQualityLevelName(r.level);
    view.targetFps = want.targetFps;
    view.targetFrameMs = 1000.0 / want.targetFps;
    view.budgetMs = want.budgetMs;
    view.gpuMs = liveGpuMsShown_;
    view.cpuMs = liveCpuMsShown_;
    // The panel's three warnings are latched with hysteresis (`StickyWarning`): raised after a second of the
    // condition, cleared after a second clearly without it. A reading sitting on a line must not show and hide the
    // line every frame -- each flip moved everything below it, which read as the whole panel flickering.
    view.paced = autoResolution_.pacing().periodMs > 0.0;
    view.recentMisses = autoResolution_.recentMisses();
    view.lastDrop = lastLiveDrop_ ? lastLiveDrop_->text() : std::string(); // ADR-1600
    view.drops = autoResolution_.stats().drops;
    {
        const auto now = std::chrono::steady_clock::now();
        const double frame = view.targetFrameMs;
        const double gpu = liveGpuMsShown_;
        view.cpuOverFrame = cpuWarning_.update(liveCpuMsShown_ > frame,
                                               liveCpuMsShown_ >= 0.0 && liveCpuMsShown_ < frame * 0.9, now);
        view.unsustainable = unsustainableWarning_.update(view.unsustainable, !view.unsustainable, now);
        // ADR-1362: paced, "over" is frames missing their deadlines; the GPU's clock-scaled time is no measure of it.
        const bool over = view.paced ? view.recentMisses > 0 : gpu > view.budgetMs;
        const bool clear = view.paced ? view.recentMisses == 0 : gpu < view.budgetMs * 0.9;
        view.atBottomOver = atBottomWarning_.update(view.atBottom && over, !view.atBottom || clear, now);
    }
    view.renderScale = renderer_->qualitySettings().renderScale;
    view.internalWidth = renderer_->stats().width;
    view.internalHeight = renderer_->stats().height;
    view.outputWidth = renderWidth_;
    view.outputHeight = renderHeight_;
    view.strategy = liveQualityStrategyLabel(want.strategy);
    view.strategyStated = engine_->liveQualityStrategyStated();
    view.transitions = liveTransitions_;
    view.heldByCpu = autoResolution_.stats().heldByCpu;
    view.atBottom = !pinned && rung >= want.lowestLevel;
    view.qualityFromCommandLine = options_.liveQuality.given;
    view.targetFromCommandLine = options_.liveTargetFps > 0;
}

// ---- ADR-1025: live Sonic input --------------------------------------------------------------------------------

LiveShow& Application::liveShow() {
    if (liveShow_ == nullptr) {
        LiveShow::Hooks hooks;
        hooks.openInput = [this](const std::string& name) { return openAudioInput(name); };
        hooks.microphoneRefused = [] { return platform::microphoneRefused(); };
        hooks.saveSettings = [this] { saveSettings(); };
        liveShow_ = std::make_unique<LiveShow>(*engine_, settings_, std::move(hooks));
        liveShow_->setCommandLineSound(options_.input.has_value() || options_.audio.has_value());
        liveShow_->personOpenedInput(options_.input.has_value());
    }
    return *liveShow_;
}

void Application::serviceLiveSonic() {
    if (panel_ == nullptr || watching_ != nullptr) {
        return;
    }
    // ADR-3389: none of this starts the transport outside a show the person started.
    LiveShow& show = liveShow();
    // --midi overrides the saved MIDI filter for the run.
    const bool justOn = serviceLiveInput(*engine_, show, store_ != nullptr && store_->show.performanceMode,
                                         projection_.active(), liveSonicWasOn_,
                                         options_.midi ? *options_.midi : settings_.live.midiInput,
                                         settings_.live.smoothing);
    panel_->liveAudioProblem = show.problem();
    // ADR-1408: an audio file named on the command line (--audio) is the scene's audio for this run -- a live
    // project measured or rendered against a known track -- so the saved capture device does not replace it
    if (justOn && liveSonicOpensSavedInput(engine_->hasLiveInput(), options_.input.has_value(),
                                           options_.audio.has_value(), settings_.live.audioInput)) {
        if (auto r = openAudioInput(settings_.live.audioInput); !r) {
            panel_->setStatus("live audio input '" + settings_.live.audioInput + "': " + r.error().message);
            log::warn("live sonic: audio input '{}': {}", settings_.live.audioInput, r.error().message);
        }
    }
}

std::string Application::inputDeviceId(const std::string& selector) {
    const auto devices = audio::listCaptureDevices();
    for (const audio::AudioDeviceInfo& d : devices) {
        if (d.id == selector || d.name == selector) {
            return d.id;
        }
    }
    for (const audio::AudioDeviceInfo& d : devices) {
        if (!selector.empty() && d.name.find(selector) != std::string::npos) {
            return d.id;
        }
    }
    return selector;
}

Result<void> Application::openAudioInput(const std::string& selector) {
    // ADR-1521: the device's remembered channel map goes in before it opens (with sources it opens through the
    // multichannel path; without, the plain one). `--input-sources` overrides it for this run.
    engine_->stopAudioInput();
    const std::string id = inputDeviceId(selector);
    if (options_.inputSources) {
        engine_->setInputSources(*options_.inputSources);
    } else {
        const auto saved = settings_.live.inputSources.find(id);
        engine_->setInputSources(saved != settings_.live.inputSources.end() ? saved->second
                                                                           : std::vector<audio::InputSource>{});
    }
    const auto main = settings_.live.inputMain.find(id);
    engine_->setInputMainChannels(main != settings_.live.inputMain.end() ? main->second : std::vector<std::uint32_t>{});
    // ADR-1521: `synthetic:<n>` is the test signal generator, for benchmarks only (it is in no device list).
    if (selector.starts_with("synthetic:")) {
        audio::SyntheticCaptureConfig config;
        config.channels = static_cast<std::uint32_t>(std::clamp(std::atoi(selector.c_str() + 10), 1, 64));
        config.realtime = true;
        return engine_->useAudioInputBackend(std::make_unique<audio::SyntheticCapture>(config));
    }
    return engine_->useAudioInput(selector);
}

void Application::writeLiveSonicLog(std::uint64_t presentNs, double gpuMs) {
    const signals::SignalBus& bus = engine_->signals();
    if (liveLogColumns_.empty()) {
        for (std::size_t i = 0; i < bus.size(); ++i) {
            const auto id = static_cast<signals::SignalId>(i);
            const auto& info = bus.info(id);
            const std::string& name = info.name;
            if (name.starts_with("sonic.") || name.starts_with("timbre.") || name.starts_with("notes.") ||
                name.starts_with("visual.") || name.starts_with("response.") || // ADR-1062
                // ADR-1605: every path a scene can take an impact from -- the stems (ADR-1520/1521), the
                // conditioned signals (ADR-1602), envelope sources (ADR-1601), the beat clock -- as --sonic-trace has
                name.starts_with("stem.") || name.starts_with("role.") || name.starts_with("signal.") ||
                name.starts_with("env.") ||
                name.starts_with("beat.") ||
                name.starts_with("audio.")) { // ADR-1721: the mix analysis whole (tempo confidence, band levels)
                liveLogColumns_.emplace_back(name, id);
            }
        }
        if (options_.traceFinals) {
            std::set<std::string> targets;
            for (const params::ModRoute& r : engine_->modulator().routes()) {
                if (r.targetParam != nullptr) {
                    targets.insert(r.targetParam->path());
                }
            }
            for (const std::string& path : targets) {
                if (const params::IParameter* p = engine_->params().find(path); p != nullptr) {
                    for (std::size_t c = 0; c < p->componentCount(); ++c) {
                        liveLogFinals_.emplace_back(path, c);
                    }
                }
            }
        }
        *liveLog_ << "frame,liveSeconds,frameNs,presentNs,gpuMs,midiMessages,notesReceived,held,audioFrames,"
                     "audioDropped,snapshotToFrameMs,gpuEndRaw,gpuCompleted,vsyncNs,vsyncPeriodNs,leadMs,vsyncShiftMs,roomMs,limitMs";
        for (const auto& [name, id] : liveLogColumns_) {
            *liveLog_ << ',' << name;
        }
        for (const auto& [path, c] : liveLogFinals_) {
            *liveLog_ << ",final:" << path << '[' << c << ']';
        }
        *liveLog_ << '\n';
    }
    const auto st = engine_->liveSonicStatus();
    *liveLog_ << liveLogFrames_++ << ',' << fmt::format("{:.6f}", engine_->liveSonicSeconds()) << ','
              << engine_->liveSonicFrameNs() << ',' << presentNs
              << ',' << fmt::format("{:.3f}", gpuMs) << ',' << st.midiMessages << ',' << st.notes << ',' << st.held
              << ',' << st.audioFrames << ',' << st.audioDropped << ',' << fmt::format("{:.3f}", st.snapshotToFrameMs);
    {
        // ADR-1605: the newest completed frame's last GPU timestamp, as the driver resolved it, and how many frames
        // have landed. The readback is a non-stalling ring, so this is an earlier frame's end, not this one's; the
        // analysis joins it to the frame it belongs to. Its zero is not the host clock's, and jumps (ADR-3378).
        const gpu::FrameTimeline& tl = renderer_->timeline();
        const auto& ts = tl.timestamps(); // an unwritten slot reads 0, so the frame's end is the largest
        *liveLog_ << ',' << (ts.empty() ? std::uint64_t{0} : *std::max_element(ts.begin(), ts.end())) << ','
                  << tl.completedFrames();
        // ADR-1609: the display's most recent vsync and period (the analysis puts the light on the vsync grid), the
        // pacer's lead and the shift it applied.
        *liveLog_ << ',' << (vsyncClock_ ? vsyncClock_->lastVsyncNs() : 0) << ','
                  << (vsyncClock_ ? vsyncClock_->periodNs() : 0) << ',' << fmt::format("{:.3f}", liveLead_.leadMs())
                  << ',' << fmt::format("{:.3f}", lastVsyncShiftMs_) << ','
                  << fmt::format("{:.3f}", options_.liveVsyncRoomMs.value_or(presentLimit_.roomMs())) << ','
                  << fmt::format("{:.3f}", presentLimit_.limitMs());
    }
    const std::vector<float>& fired = engine_->frameEvents();
    for (const auto& [name, id] : liveLogColumns_) {
        // ADR-1605: an event is cleared at the end of its update, so it is read from what that update fired
        const float v = bus.info(id).isEvent ? (id < fired.size() ? fired[id] : 0.0f) : bus.value(id);
        *liveLog_ << ',' << fmt::format("{:.5g}", static_cast<double>(v));
    }
    for (const auto& [path, c] : liveLogFinals_) {
        const params::IParameter* p = engine_->params().find(path);
        *liveLog_ << ',' << (p != nullptr && c < p->componentCount() ? fmt::format("{:.6g}", p->finalComponent(c))
                                                                      : std::string());
    }
    *liveLog_ << '\n';
}

} // namespace avgen::app

namespace avgen::app {

void Application::captureLiveFrame(const FrameTime& time) {
    if (liveCaptureFrames_++ % static_cast<std::uint64_t>(options_.liveCaptureEvery) != 0) {
        return;
    }
    const std::filesystem::path dir = *options_.liveCapture;
    if (!liveCaptureIndex_) {
        std::filesystem::create_directories(dir);
        liveCaptureIndex_ = std::make_unique<std::ofstream>(dir / "frames.csv");
        *liveCaptureIndex_ << "file,frameNs,liveSeconds\n";
    }
    const std::uint64_t ns = engine_->liveSonicFrameNs();
    const rendering::ShaderFrameInputs shaderInputs{&engine_->shaderLayers(),
                                                    engine_->hasFrame() ? &engine_->latestFrame() : nullptr,
                                                    engine_->barPhase(), &engine_->waveform()};
    auto image = renderer_->renderToImage(engine_->scene(), time, options_.liveCaptureWidth,
                                          options_.liveCaptureHeight, &shaderInputs);
    if (!image) {
        log::warn("--live-capture: {}", image.error().message);
        return;
    }
    const std::string name = fmt::format("f{:06d}.ppm", liveCaptureFrames_ - 1);
    if (auto r = gpu::writePpm(*image, dir / name); !r) {
        log::warn("--live-capture: {}", r.error().message);
        return;
    }
    *liveCaptureIndex_ << name << ',' << ns << ',' << fmt::format("{:.6f}", engine_->liveSonicSeconds()) << '\n';
}


// ADR-1562: one frame of the "compiling shaders" screen, drawn while the renderer's pipelines compile at startup (the
// pipeline wait hook calls it about every 30 ms). It keeps the window serviced -- moved, resized, not marked as not
// responding -- and says what is happening and how far it has got.
// ADR-3454: while the renderer's pipelines are built: the window answers, and the splash says how far it is.
void Application::serviceStartWait(const gpu::PipelineCompileProgress& progress) {
    if (!window_ || !imgui_) {
        return;
    }
    const auto events = window_->pollEvents([this](const SDL_Event& e) { imgui_->processEvent(e); });
    if (events.quit || events.closeRequested) {
        bootQuitRequested_ = true; // honoured when init can stop: it cannot abandon a pipeline half-way
    }
    handedAtStart_.insert(handedAtStart_.end(), events.droppedFiles.begin(), events.droppedFiles.end());
    if (events.resized) {
        context_->configureSurface(window_->pixelWidth(), window_->pixelHeight());
    }
    if (startSplash_ != nullptr) {
        startSplash_->pipelines(progress.started, progress.landed);
    }
}

// ADR-3454: after each presented frame until the splash is gone: Studio is shown once a few frames running had nothing
// left to open, or something is asking the person, or it has drawn for so long that waiting helps nobody.
void Application::serviceStartReveal() {
    if (startSplash_ == nullptr || window_ == nullptr) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (startDrawing_.time_since_epoch().count() == 0) {
        startDrawing_ = now;
        startSplash_->reached(0.97);
    }
    const bool opened =
        handedAtStart_.empty() && !pendingOpen_.has_value() && (store_ == nullptr || store_->session.known);
    startSettledFrames_ = (opened || closeGate_.busy()) ? startSettledFrames_ + 1 : 0;
    if (startSettledFrames_ < 3 && now - startDrawing_ < std::chrono::seconds(20)) {
        return;
    }
    if (startSplash_->finished()) {
        window_->reveal();
        startSplash_ = nullptr;
    }
}

} // namespace avgen::app
