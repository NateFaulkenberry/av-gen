---
id: reference/command-line
title: Command Line
category: Reference
summary: The common flags, every AVGEN environment variable, and the exit codes. avgen --help lists the rest of the flags.
order: 92
audience: expert
tags: cli, command line, flags, headless, environment, arguments
keywords: command line options; headless render; how do i render from the terminal; avgen flags; environment variables
related: rendering/offline-render, performance/instruments, performance/diagnosis
features: subsystem.cli
---

# Command Line

This page covers the flags most work needs; it is not complete. `avgen --help` prints the full flag list. The
`AVGEN_*` environment variables are all listed below (a test keeps the list complete).

## Loading

| Flag | Does |
|---|---|
| `--audio <file>` | load an audio file at startup |
| `--scene <file>` | load a glTF/GLB scene |
| `--env <file>` | load an equirectangular `.hdr` |
| `--composition <file>` | load a scene composition (`avgen-scene` JSON) |
| `--project <file>` | load a project |
| `--workspace <name>` | the workspace to land in: `overview`, `create`, `inspect`, `edit`, `render` or `advanced`; `advanced` works without a project |
| `--example <name>` | open a built-in example by name |
| `--generate <file>` | compose a world from a recipe |
| `--shader <file>` | add a background shader layer (repeatable) |
| `--post <file>` | add a post shader layer (repeatable) |

## Rendering

| Flag | Does |
|---|---|
| `--render <out>` | offline render, headless, to a directory or a video file |
| `--format <kind>` | `png`, `exr` or `video` |
| `--range <a>:<b>` | time range in seconds; either side may be empty |
| `--codec <id>` | `prores4444`, `prores422`, `h264`, `hevc`, or an ffmpeg encoder name |
| `--quality <0-100>` | video quality |
| `--queue <file>` | run a render queue, headless |
| `--fps <n>` | offline frame rate (default 60) |
| `--capture <file>` | write the last frame; `.png` gives a PNG, anything else a PPM |
| `--tier <t>` | `preview`, `realtime`, `high` or `offline` |
| `--headless` | no window; `--render` and `--queue` imply it |
| `--camera <name>` | look through this authored camera (display name or slug) for the whole run: `--render`, `--headless`, `--lab-case`, `--live-profile`. It holds the frame whatever the director does; an unknown name fails and lists the cameras (ADR-2231) |
| `--camera-pose <ex,ey,ez,ax,ay,az[,fov]>` | look from a fixed eye at a fixed aim instead; without the seventh number the film's field of view is kept (ADR-2231) |

**A render waits its turn on the GPU** (ADR-2165). `--render`, `--queue` and the Render workspace run on the engine
host's job queue and take the machine's GPU lock -- `tools/gpu-lock.sh`'s -- for as long as each job renders. Run
under `tools/gpu-lock.sh` the lock is already yours. Otherwise, while another process holds it, the run logs
`waiting for the GPU lock (held by ...)` (the Jobs list shows it) and waits up to `AVGEN_GPU_LOCK_TIMEOUT`.

**`--capture` is the headless loop's last frame, not a render's** (ADR-2168). It is drawn by the editor's own
renderer (the live path, no warm-up, no pre-roll), which is what lets it show a `--debug-target` view; a render
job's frame at the same time is a different image (measured: see ADR-2168). For the deliverable's pixels at a time,
render one frame: `--render out/ --range t:t+1/fps`, or `render.capture` through `avgen call`.

**Runs that draw no frames create no GPU device** (ADR-2166): `--render`, `--queue` (until their job starts),
`--pathtrace`, the audits (`--audit-routes`, `--propose-reactivity`, `--sonic-trace`, `--validate-space`,
`--trace-jumps`), and `--headless ... --frames 0` (an `--ai-script` or `--save-project` run that renders nothing).

## Audio and control

| Flag | Does |
|---|---|
| `--input [name]` | analyze a live capture device; the name is optional |
| `--osc-port <n>` | the OSC port (overrides the project's); in a headless or scripted run it also opens the listener |
| `--osc-bind <addr>` | the interface OSC listens on. Default `127.0.0.1` (this machine only). `0.0.0.0` listens on every interface: anyone on the network can then set any parameter, so a warning is logged |
| `--no-osc` | open no OSC listener, even in the editor |
| `--midi <filter>` | MIDI sources for this run (name substring or `*`); in a headless or scripted run it also opens MIDI input |
| `--list-audio-devices`, `--list-midi` | enumerate and exit |
| `--play` | start playing immediately. A project otherwise opens stopped, a live one too |
| `--parked-clock <ambient\|frozen>` | the editor's world clock while the transport is parked: `ambient` (default) keeps the world moving; `frozen` holds it, so a parked frame costs a static one. Never changes a render |
| `--start-at <s>` | live editor: put the playhead at second *s* before the first frame (a diagnostic, for profiling one shot) |
| `--direct` | cut the camera to the loaded track |

## Output and sharing

| Flag | Does |
|---|---|
| `--output <d>[:fullscreen\|:WxH]` | an output window on display `d` (repeatable) |
| `--syphon <name>` | publish the frame as a Syphon server (macOS) |
| `--ndi <name>` | publish as an NDI source (needs the NDI runtime) |

## Diagnostics

| Flag | Does |
|---|---|
| `--profile-cpu` | print the main thread's phase distribution on exit |
| `--profile-csv <f>` | one row per frame; implies `--profile-cpu` |
| `--debug-target <t>` | show an auxiliary target: `normal`, `roughness`, `velocity`, `emission`, `ids`, `occlusion`, `depth` |
| `--disable <list>` | switch phases off: `shadows`, `ao`, `volume`, `post`, `shadowmask` |
| `--ab <phase>`, `--ab-blocks <n>` | headless A/B: the baseline and the phase switched off (or a quality arm), interleaved in one process; `--ab none` is the noise floor |
| `--live-frame` | with `--headless` (and so `--ab`): measure the frame the **live editor** renders (live sky schedule, velocity on demand, compiled materials, live antialiasing) instead of the offline frame. Use it for live performance decisions (ADR-1809) |
| `--canvas-scale <f>` | render at this fraction of the canvas's pixels, 0.25 to 1 |
| `--canvas-size <w>x<h>` | pin the editor canvas's render target to exactly this many pixels, whatever the window and the panels; the picture is letterboxed into the canvas, and the window opens on the main display. For measurement: the run's last log line, `phase2: final canvas`, reports the render target, whether it was pinned, the window's pixels and the display (ADR-2363) |
| `--stress <seed>` | apply random slider-like actions every frame |
| `--ui-script <arms>` | drive the editor repeatably: `hover`, `sliders`, `panels`, `select`, `scrub`, `camera`, `tabs`, `viewpoint` (take the editor viewpoint, drag, play and seek; fails if anything but the drag moves the frame), `golive` (start a show, run every command and ask every tool; fails if any edits the show; not in `all`), or `idle` or `all` |
| `--e2e <filter>` | run the Studio E2E suite: scripted pointer and keyboard input through Studio, checked against what each interaction did. `<filter>` is a comma list of categories, test ids and tags (`smoke`, `all`). Use `tools/studio-e2e/run.sh`, which sets up the scratch home, preferences and GPU lock |
| `--e2e-out <dir>` | where `--e2e` writes `report.md`, `report.json`, captures and inventories (default `./studio-e2e-out`) |
| `--e2e-list`, `--e2e-count <filter> <home\|handed\|project>`, `--e2e-merge <dir>` | list the E2E tests; count what a filter selects in one Studio process; merge the processes' reports into one (exit 8 on a failure) |
| `--frames <n>` | exit after n frames. Headless, `--frames 0` draws none (ADR-2166; before, 0 meant the default 120) |
| `--log <level>` | `trace`, `debug`, `info`, `warn`, `error` |

## Session

`--size <w>x<h>` sets the window size in points. **Without it the window opens maximised.**

**Live control is the editor's** (ADR-2133). The editor opens OSC on `127.0.0.1:9000` and MIDI input.
Every other run (`--headless`, `--render`, `--capture`, `--capture-ui`, `--ui-script`, `--ai-script`,
the audits) opens neither unless `--osc-port`/`--osc-bind` or `--midi` asks.

`--save-project <f>` writes the project on exit. With
`--drop-pinned-overrides` the save leaves out values that only repeat the scene's (what a save before
ADR-2132 wrote), so scene-file edits reach them again.

`--project <project> --export-project <Name.avgen>` makes a copy for sharing and ends: no window, no GPU, and it never
replaces anything. Add `--with-sources`, `--with-videos` or `--with-recordings` for what is otherwise left out. See
[Projects and files](help://start/projects).

## Shows and the GPU

While Studio is running a show (ADR-2176) -- an output or projection window open, a Syphon/NDI share, or performance
mode on (set by the live workspace; reasons `output`, `share`, `performance`) -- it holds the machine's GPU lock (holder `avgen-studio-show`) and starts no GPU
job of its own: a Render press or a render-queue entry waits, phase `held: show active (...)`; a render already
running pauses between frames and resumes when the show stops; the assistant's `render.*` and `performance.*`
calls answer `BUSY` with `details {field: "show", reasons}`. Agents' `tools/gpu-lock.sh` runs and `avgen serve`
renders wait for the show to end. Studio takes the lock with one non-blocking attempt; if another process already
holds it the show runs anyway, logs `show: the machine GPU lock ... is held by '<holder>'`, and takes the lock
when it frees. `session.info` reports `show {active, reasons, remainingSeconds, gpuLock}`.
Playing the transport while editing, live audio input, and MIDI/OSC controllers being connected are not a show on
their own: renders and agents' GPU work are not held for them.

## Version and contracts

These need no window, no GPU and no project, and print to stdout.

| Command | Does |
|---|---|
| `--version` | one line: engine version, API level, the revision the build came from (with `-dirty` if the tree had uncommitted changes) and the build type |
| `--describe <what> [--out <dir>]` | the published contracts as JSON: `tools` (the tool catalogue), `errors` (the error codes), `schema:project` and `schema:scene` (the document schemas, JSON Schema 2020-12), `features` (the feature ids this build can parse: scene keys, node kinds, effect kinds, render outputs, AOVs; printed only), `version`, `baseline` (the contract at this API level, for the breaking-change check), or `all`. With `--out` it writes the artefacts under `<dir>` instead: `schemas/tool-catalogue.json`, `docs/api/tools.md`, `docs/api/errors.md`, `docs/api/protocol.md`, `schemas/avgen-project.schema.json`, `schemas/avgen-scene.schema.json` (`tools/gen_api.sh` runs it on the repository) |
| `--describe-ui [--out <dir>]` | Studio's generated tool ids (`src/ui/session/tool_ids.gen.hpp`), from the same registry; printed, or written under `<dir>` (`tools/gen_api.sh` runs it after `--describe all`) |

## Driving the engine from another program: `serve` and `call`

Two sub-commands run the engine for another program, through the same tools Studio's assistant uses. Both come
first on the command line (`avgen serve ...`, `avgen call ...`), and neither starts the application: **no window,
no settings file, no OSC port and no MIDI input**. A GPU device is created only when the first render job starts
(`render.capture`, `render.start`), and each job takes the machine's GPU lock -- the same lock directory
`tools/gpu-lock.sh` uses -- for as long as it renders, so a render and an agent's locked GPU job never share the
GPU. A session that never renders never creates a device. The log goes to stderr; stdout carries only the protocol
or the result, and anything else the engine prints is sent to stderr.

| Command | Does |
|---|---|
| `serve --stdio` | a JSON-RPC 2.0 server on stdin and stdout, one message per line: `initialize`, `tools/list`, `tools/call`, `shutdown`, with `notifications/progress` and `notifications/log` (`docs/api/protocol.md`). One session for the life of the process. `shutdown`, or the end of stdin, rolls back an open transaction and exits; nothing is saved unless a client calls `project.save` |
| `mcp` | the same server speaking the Model Context Protocol (revision 2025-11-25) for an MCP client: `initialize`, `tools/list`, `tools/call`, `ping`, `logging/setLevel`. Tool names are the `mcpName`s (`parameter_set`); each result's `structuredContent` is the same envelope `serve` answers. Same flags as `serve`; `--stdio` is implied. Client configuration and the name table: `docs/api/mcp.md` |
| `call <tool> ['<json>']` | one tool call in a fresh session; prints its envelope (`success`, `result`, `summary`, `changes`, `warnings`, `transaction`, `job`, and `error` on failure) as JSON |
| `call --calls <file.json>` | a list of calls, `[{"tool": "...", "arguments": {...}}, ...]`, in one session; prints `{"success", "calls": [{"tool", "envelope"}]}`. Every call runs, even after one fails |

Flags for both:

| Flag | Does |
|---|---|
| `--root <dir>` | a folder the session may read and write; a bare project name (`project.create {"name": "demo"}`) is made in the first one, as `demo.avgen` (`"demo/"` makes a plain folder). Repeatable |
| `--read-root <dir>` | a folder it may read (models to import, recipes). Repeatable |
| `--write-root <dir>` | a folder it may write, and so read. Repeatable |
| `--allow-subprocess` | tools may start child processes (`performance.profile_scene` and its family) |

`call` also takes `--project <p.json>` (open it first; its folder becomes readable and writable) and `--save`
(save the project after the calls, if they all succeeded). A job of any kind that a `call` started and did
not `job.wait` for (a render, a song analysis, an asset check) is run to the end before the process exits. If such a
job fails, its reason is in the log on stderr, and the exit code is 1. Ctrl-C cancels what is running and exits with
130; a second Ctrl-C ends the process at once.

**With no root, every path is refused** with `PERMISSION_DENIED`: a session is never given a folder by guessing.
Each root must exist, and is made absolute once, on the command line; inside the session a relative path means
the open project's folder (or the first write root), never the directory you started in.

`call`'s exit codes: 0 success; 1 a tool or a job it started failed (the envelope is still printed); 2 bad
arguments; 7 the host could not start (or `--project` would not open); 130 stopped by Ctrl-C. `serve` exits 0, 2 for
bad arguments, 7 if the session could not be created.

## Environment variables

| Variable | Does |
|---|---|
| `AVGEN_SHADER_DIR` | prepended to the shader search path |
| `AVGEN_PREFS_DIR` | Studio's preferences folder instead of the per-user one (made if missing): the Recent list, the layout, the window's dock tree, the settings, the MIDI rig and the assistant's `projects/` folder. Every scripted, captured or test run of the app sets it, so it never changes your own. A folder that cannot be made means no preferences at all, never your own |
| `AVGEN_AGENT` | `serve`, `call`, `--render`, `--queue` and Studio's Render workspace: the name a render job writes into the machine GPU lock's `holder` file (else `avgen-<pid>`), as `tools/gpu-lock.sh` does |
| `AVGEN_GPU_LOCK_TIMEOUT` | `serve`, `call`, `--render`, `--queue` and Studio's Render workspace: seconds a render job waits for the machine GPU lock before it fails `BUSY` (default 3600, as `tools/gpu-lock.sh`) |
| `AVGEN_EXAMPLES_DIR` | prepended to the examples search path |
| `AVGEN_NAV_CACHE` | where built navigation meshes are cached, keyed by a hash of the geometry and the settings (ADR-2221; default `~/Library/Caches/avgen/navmesh`). Deleting the directory only costs the next build |
| `AVGEN_ANALYSIS_CACHE` | where audio analyses (the song's, its timbre, each stem's) are kept between opens, keyed by a hash of the audio, every analysis setting and the analyzers' own fingerprint (ADR-3071; default `~/Library/Caches/avgen/analysis`); `off` (or `0`) analyses every time. Deleting the directory only costs the next open its analysis time |
| `AVGEN_ANALYSIS_CACHE_MB` | the analysis cache's size limit in MB (default 2048); past it the least recently used analyses are deleted |
| `AVGEN_BACKGROUND_OPEN` | `0` opens projects in one blocking step, as before ADR-3072; by default the project is prepared on a worker (its audio analysed, its scene's files loaded) while the open project keeps running, and only the swap holds a frame |
| `AVGEN_FAKE_CLAUDE` | `--ai-script` only: the test build's stand-in for Claude Code that plays the script (default: `tests/avgen_fake_claude` in the build folder). It needs no account and sends nothing anywhere |
| `AVGEN_E2E_GROUP` | `--e2e` only: `home`, `handed` or `project`, the Studio process this is (which tests it runs). Set by `tools/studio-e2e/run.sh` |
| `AVGEN_E2E_OPEN` | `--e2e` only: a package the test run sends to Studio before its first frame, as a double click in Finder does. Set by `tools/studio-e2e/run.sh` |
| `AVGEN_E2E_REPO` | `--e2e` only: the repository, for the fixtures a test copies |
| `AVGEN_E2E_VISUAL` | `--e2e` only: `1` compares the captures with the local baselines |
| `AVGEN_E2E_ACCEPT` | `--e2e` only: `1` takes this run's captures as the baselines (never automatic) |
| `AVGEN_E2E_BASELINES` | `--e2e` only: the baselines folder (default `~/Library/Caches/avgen-studio-e2e/baselines`; never committed) |
| `AVGEN_E2E_TRACE` | `--e2e` only: set to anything to log one line a frame of focus, popup and input state (finding why a scripted gesture did nothing) |
| `AVGEN_E2E_REHEARSAL_PERF` | `--e2e` only: set to anything to run the rehearsal frame-time test, with a heavy `--project`; unset, the test is skipped |
| `AVGEN_E2E_PICK_INLINE` | `--e2e` only: set to anything to make the note picker's look at the scene on the frame thread, as before it had a worker, so that the test of it can be seen to fail |
| `AVGEN_HELP_DIR` | where this Help system looks for its content first |
| `AVGEN_PERFORM_PREVIEW_TIMING` | measurement only: time the Perform output preview's pass on the GPU and, after 600 frames in Perform, log its CPU, GPU and total cost and the frame interval. The budget never latches in this mode (ADR-2424) |
| `AVGEN_PERFORM_PREVIEW_OFF` | measurement only: Perform does not refresh its output preview, so the same run gives the frame interval without it (ADR-2424) |
| `AVGEN_FRAME_TIME_PROBE` | measurement only: `<label>[:<frames>]` (default 1200). After 600 settling frames, log the frame interval's p50, p99, max and the frames longer than one and a half vsyncs, once (ADR-2446) |
| `AVGEN_FRAME_TIME_GOLIVE` | measurement only: with the probe, turn performance mode on and enter Perform first, so the run is measured with a show running (ADR-2446) |
| `AVGEN_TIMELINE_SPANS` | any value: every cloud pass also writes its own start timestamp, so the time between two cloud passes (shown as `clouds.gap`) is told apart from what a pass took (ADR-2641); other passes are unchanged |
| `AVGEN_PASS_DUMP` | any value: an offline render prints one `[passes]` line (the frame number, its total and every label with its milliseconds) to standard error for every frame whose GPU timeline has landed (ADR-2641) |
| `AVGEN_TIMELINE_RAW` | dump raw GPU timestamps to standard error |
| `AVGEN_VOLUMETRIC_REPEAT` | diagnostic only: encode volumetric lighting's inject and integrate passes n times a frame (1..64, identical pixels) to measure their cost by amplification; ignored, with a warning, at the Offline tier (ADR-2210) |
| `AVGEN_FRAME_COUNTERS` | log the submission split every thirtieth frame |
| `AVGEN_CPU_STAGES` | log the CPU stage split every thirtieth frame |
| `AVGEN_SLOW_PHASE_MS` | log what was being written on any frame slower than this |
| `AVGEN_SLOW_FRAME_MS` | log every phase over 1 ms of any frame whose interval passes this many ms (ADR-1980) |
| `AVGEN_PROFILE_EDIT_EVERY` | measurement only: a headless `--live-profile` counts the project as edited every this many frames, so the cost of measuring the heavy passes again shows (ADR-3386) |
| `AVGEN_SLIDER_FILTER` | restrict the `sliders` script arm to a path prefix |
| `AVGEN_UI_SELFTEST` | log SDL and ImGui input routing every thirtieth frame |
| `AVGEN_VIEWPORT_PROBE`, `AVGEN_VIEWPORT_DRAG` | synthesise a viewport click or drag |
| `AVGEN_NO_WARMUP` | skip the two warm-up frames before an offline render |
| `AVGEN_CLOUD_CONVERGE_ROUNDS` | the rounds of march and resolve clouds with no history are converged over in one frame (ADR-3441; 12). 1 is the single raw march there was before. A measurement arm only |
| `AVGEN_NO_CLOUD_SEETHROUGH` | composite the clouds over see-through meshes as if they were not there, as before ADR-3446 (set to any value). A measurement arm only |
| `AVGEN_NO_TEMPORAL_PREROLL` | skip the temporal pre-roll: a render of a range then opens with an empty frame history instead of the history a render from the start had. A measurement arm only |
| `AVGEN_FFMPEG` | path to an ffmpeg executable |
| `AVGEN_NDI_LIB` | path to libndi |
| `AVGEN_QUALITY` | path to the Quality Lab CLI (`avgen_quality`) the live optimizer runs |
| `AVGEN_TEXTURE_COMPRESSION` | `0`: Studio uploads every material texture uncompressed (RGBA8) instead of swapping in its compressed (ASTC) form, for an A/B comparison. Unset, Studio compresses; offline renders never do |
| `AVGEN_DAWN_TOGGLES` | `a,b`: enable Dawn device toggles (investigation only; `dump_shaders` with `--log debug` dumps MSL) |
| `AVGEN_PIPELINE_TIMING` | log every pipeline's creation time |
| `AVGEN_FRAME_INPUT_HASH` | a path: write one JSON line per rendered frame with a hash of every buffer the renderer uploaded, per upload site, so two renders that differ can be compared input by input; costs nothing when unset |
| `AVGEN_SUBMIT_WAIT` | any value: wait for the queue to drain after every command-buffer submission the renderer makes (the debug arm of ADR-2640, for telling a missing dependency between two submissions from a CPU-side cause); unset, a submission is exactly `Queue::Submit` |
| `AVGEN_NO_LEDGER` | any value: finish command buffers without the execution stamp ADR-2700 adds to each, as before it (a measurement arm; a hang that discards one buffer of a frame then goes unseen) |
| `AVGEN_CLOUD_BAND_UNITS` | a number: the offline cloud march's band budget, in march units, in place of the tier's 2^27 (a measurement arm, ADR-2710) |
| `AVGEN_NO_BAND_TARGET` | any value: the offline cloud march is cut by the work budget alone and the pipeline warm-up is not split, as before ADR-2710 (a measurement arm; the render is then exposed to the GPU hangs it removes) |
| `AVGEN_LEDGER_EAGER` | any value: after every submission wait for the queue and read that buffer's stamp at once, logging `[ledger] buffer 'X' did NOT run` with the time it ran (a diagnostic: it names the first buffer the GPU discards) |
| `AVGEN_SUPERVISED` | set by a sequence render's supervisor for the render it starts (ADR-2701); a render that sees it does not supervise itself |
| `AVGEN_MAX_GPU_RESTARTS` | the supervisor's limit on re-runs after a GPU failure (default 30) |
| `AVGEN_GPU_RESTART_PAUSE` | seconds the supervisor waits before a re-run (default 15, the GPU finishes its own restart first) |
| `AVGEN_TEXTURE_SHARING` | `off`: every asset uploads its own copy of each image it references, as before ADR-2110 (the measurement arm); by default an image file is one texture however many assets reference it |
| `AVGEN_PIPELINE_CACHE` | `off` (or `0`): run without the persistent pipeline cache; `<dir>`: keep it there instead of `~/Library/Caches/avgen/pipeline-cache` (ADR-1811). Startup only: it never changes a frame |
| `AVGEN_SHADOW_STATS` | log the shadow views every thirtieth frame |
| `AVGEN_EDITOR_TRACE` | print the editor's per-frame inputs and what it made of them |
| `AVGEN_HEIGHT_CENSUS` | count terrain height queries and print the census at exit |
| `AVGEN_TRACE_DEBUG` | print each river course's trace while a world generates |
| `AVGEN_ASTRAL_TRACE` | log the Astral renderer's steps each frame |
| `AVGEN_HELP_SELFTEST` | step through every Help page once (a self-test) |
| `AVGEN_CAPTURE_WORLD_INSPECTOR` | `environment`, `camera` or `node:<name>`: pin the World panel's Inspector for a capture |

### Measurement arms

Each of these turns a later optimisation or fix off, so its before and after can be measured in one binary. **They
change what a frame costs or shows.** Since ADR-1803 every `AVGEN_*` variable that is set is logged as a warning when
`avgen` starts and recorded in a live profile's conditions (`environment`); `tools/live_perf_baseline.py write` refuses
a run that had any.

| Variable | Restores |
|---|---|
| `AVGEN_LEGACY_PROCGEN=1` | the pre-ADR-233 double procedural generation |
| `AVGEN_SYNC_PIPELINES=1` | pipeline creation on the calling thread (before ADR-1562) |
| `AVGEN_RENDER_INTERPRETED=1` | an offline render (`--render`, a render job) draws its material programs through the interpreter (before ADR-1812). In the headless benchmark the same comparison is the `--ab interpreted` arm |
| `AVGEN_NO_CONTROL_REPLAY` | a seek without the control replay (before ADR-1168; the seek lands where a play does not) |
| `AVGEN_NO_SEEK_DEFERRAL` | an interactive seek that is never deferred |
| `AVGEN_SEEK_BODY_STEPS=<n>` | the seek's body-step ceiling (0 = none; default ADR-700's) |
| `AVGEN_SEEK_MODE=window` | the entity seek's re-simulation window instead of checkpoints |
| `AVGEN_SCATTER_WORKERS=<n>` | the scatter's worker count |
| `AVGEN_NO_TERRAIN_CACHE` | a terrain rebuilt for every node placement |
| `AVGEN_KEEP_ASSET_CACHE=1` | every asset cache entry kept (before ADR-1392) |
| `AVGEN_HEIGHT_CACHE=0`, `AVGEN_PATH_CUTOFF=0`, `AVGEN_LEVEL_BLEND=0` | the terrain height query without its cache, path cut-off or level blend |
| `AVGEN_NAV_FORCE_TRUST=1` | the navigation grid's terrain trust forced on |
| `AVGEN_DIAG_NO_SIGHTLINE` | a character's visibility signal without its sightline march |
| `AVGEN_NO_TILE_MOTION` | a tiles ground's bodies read the planning surface, not the song's recorded ground (before ADR-1998) |
| `AVGEN_THROW_ADR1998` | a crest throw at the swing's fastest rise, with no crouch (ADR-1998's timing, before ADR-2000) |
| `AVGEN_THROW_LANDSCAPE` | a crest throw read on the landscape alone, not the drawn tile (ADR-2001, before ADR-2002) |
| `AVGEN_PREROLL_ALL_FULL` | an offline range's pre-roll draws every frame in full (set to any value), not only the last frames, with the earlier ones simulate-only for the particles (ADR-2235). A measurement arm: it costs more and is for comparing the two |
| `AVGEN_SPAWN_BASE_FULL` | an offline range counts the spawns before its start with the whole `Engine::update` per frame (set to any value), not the drivers-only pass (ADR-2393). A measurement arm: the counts are the same, the pass is ~20x slower |
| `AVGEN_DRAFT_CROWD_OFF` | the editor's Draft view does not narrow the crowd (set to any value): its non-hero rigs keep their authored pose rates and are drawn at any distance (ADR-2470). A measurement arm for Draft without the treatment |
| `AVGEN_DRAFT_CITY_BATCH_OFF` | Draft's city is not batched (set to any value but `0`): its procedurals draw one at a time, as ADR-2421 drew them, at the same levels and in the same passes (ADR-2510). A measurement arm for Draft without the batch |
| `AVGEN_DRAFT_CITY_LIGHTS_OFF` | Draft's city keeps its full light budget (set to any value but `0`): its procedurals shade every light in their froxel, in index order, as ADR-2421 left them (ADR-2515). A measurement arm for Draft without the city's light budget |
| `AVGEN_HELD_FRAME_OFF` | Studio's Draft view never holds a frame (set to any value): while Draft is parked on a frozen clock with nothing changed, the scene pass is normally not recorded and the last image is re-presented (114 D2, ADR-2570). A measurement arm for Draft without the held frame |
| `AVGEN_LIVE_SPLIT_OFF` | any value: Studio submits each live frame as one command buffer, as before ADR-3060 (a measurement arm; a heavy first frame is then exposed to the GPU hang it removes) |
| `AVGEN_NO_SLICING` | any value: every render pass is drawn in one piece, however long it runs (a measurement arm; a large picture is then exposed to macOS stopping it) |
| `AVGEN_NO_PIPELINE_RETAIN` | any value: each capture or render builds its unlit and refraction pipelines again instead of finding the ones the last made (a measurement arm; about 0.3 s more on the first frame) |
| `AVGEN_SLICE_ROWS` | a number of rows: every large render pass is drawn in bands of that many rows (rounded up to a multiple of 32), each waited for (a proof arm; the picture is the same and the render much slower) |
| `AVGEN_LIVE_MARCH_WAIT` | any value: Studio times every live cloud march to the band target, the light ones included, as ADR-3060 first shipped (a measurement arm for ADR-3064) |
| `AVGEN_SAFE_RUNG_OFF` | any value: a project opens at the Ultra live level instead of where it last settled on this machine or Medium (a measurement arm for ADR-3062) |
| `AVGEN_UNWATCHED_DRAW` | any value: Studio draws the world even when nothing shows it (Overview, Home), as before ADR-3063 (a measurement arm) |
| `AVGEN_BEAT_THIS_DIR` | the only folder searched for the Beat This! beat model (ADR-3204). The model must still be the one the app accepts; any other counts as not installed, and the engine's own beats are used |
| `AVGEN_BEAT_THIS_COMPUTE` | `cpu`: the beat model runs on the processor alone, not the Neural Engine. The results are kept separately from the normal ones |
| `AVGEN_MUSIC_PROVIDERS` | `off`: song analysis uses the engine's own beats, sections and key, never the beat model or Apple's music analysis (ADR-3204) |
| `AVGEN_SEGMENT_TIMING` | an offline render waits for each split command buffer and each cloud pass and prints `[segment] name ms` to stderr (set to any value; ADR-2445). A diagnostic: it adds a wait per segment |

## Signing the build (optional)

By default `avgen` carries the linker's ad-hoc signature, which changes with every build. To give it one stable identity
(so macOS privacy grants such as Desktop access survive a rebuild), configure with your code-signing certificate:
`cmake -DAVGEN_CODESIGN_IDENTITY="Developer ID Application: Your Name (TEAMID)" build/release`, or pass its SHA-1 hash
instead. Each build then signs `avgen` as `com.avgen.avgen`. Left empty (the default) nothing is signed. The first signed
build may ask whether `codesign` can use the key in your keychain; choose Always Allow.

## Exit codes

| Code | Meaning |
|---|---|
| 0 | success |
| 1 | bad arguments, or initialisation failed |
| 2 | a render, resize or queue failed |
| 3 | the GPU device was lost |
| 4 | `--capture` could not write its file |
| 5 | the run finished but reported GPU errors |
| 6 | `--save-project` failed on exit |

> [!NOTE]
> `--format` reports its own error as *"--output expects png, exr or video"*, naming the wrong flag.
> The flag to fix is `--format`.
