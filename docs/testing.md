# Testing

Strategy: ADR-009. Tests are Catch2 v3, discovered into CTest with labels `unit` (GPU-free,
`avgen_tests`) and `gpu` (`avgen_render_tests`, skips itself when no adapter is available).

```sh
ctest --preset release               # everything -- the configuration to verify a change in
ctest --preset debug                 # everything, with assertions and a debugger
ctest --preset debug -L unit         # GPU-free only
ctest --preset debug -L gpu          # rendering tests
cmake --preset asan && cmake --build --preset asan && ctest --preset asan   # ASan + UBSan
cmake --preset tsan && cmake --build --preset tsan && ctest --preset tsan   # ThreadSanitizer
./build/debug/src/avgen --audio track.wav --play --frames 900 --stress 7    # random UI-like actions
./build/debug/tests/avgen_tests "[analysis]"   # Catch2 tag filter
./build/debug/tests/avgen_tests "[audio][device]"  # tests needing an output device (SKIP if none)
```

The GPU is shared: every GPU run goes through `tools/gpu-lock.sh`. To see who holds it and who is queued, or to pause
or kill, the owner uses `tools/avgen-gpu-queue` (`docs/development/gpu-queue-tool.md`, ADR-2392).

## Which build to run

**Verify a change against `--preset release`.** Debug is for stepping through a failure, not for
deciding whether the suite is green.

Both configurations pass. The difference is what the `[performance]`-tagged tests can measure: a
wall-clock ceiling means nothing without the optimiser, and those are checked only in an optimised
build (see `kOptimised` in `tests/integration/test_world_navigation.cpp`, which records the measured
gap -- the same navigation grid builds in 161 ms release and 5,080 ms debug, 31x apart). A ceiling
loose enough to hold in both would catch nothing.

What those tests assert unconditionally is the half that does not vary: cells expanded per route,
routes found, object counts. Those are properties of the algorithm rather than of the code
generator, they are identical to the unit in both builds, and they are the stronger check -- "the
search stopped being bounded" is caught exactly by a count, and only through a proxy by a
millisecond.

Catch2 tags are not CTest labels here: only `unit` and `gpu` are registered as labels
(`catch_discover_tests` in `tests/CMakeLists.txt`), so `ctest -L performance` selects nothing. Reach
a tag through the test binary instead: `./build/release/tests/avgen_tests "[performance]"`.

## What is covered (milestone 0.1)

| Area | File | Highlights |
|---|---|---|
| core | `tests/unit/test_core.cpp` | fixed-step and realtime clocks, seek; PCG32 reference values; SPSC ring incl. concurrent producer/consumer; triple buffer |
| headers | `tests/unit/test_headers.cpp` | every public header compiles standalone; `Parameter<T>` for all supported types |
| audio | `test_audio_file.cpp`, `test_analysis_stream.cpp`, `test_audio_player.cpp` | WAV round trip via miniaudio, mono downmix, zero-padding, missing/invalid files, odd sample rates; discontinuity markers are exact under concurrency; device playback: position advance/pause/seek/end-of-file/restart (skipped without a device) |
| analysis | `test_fft.cpp`, `test_analyzer.cpp`, `test_analysis_track.cpp`, `test_analysis_runner.cpp` | 440 Hz peak bin and magnitude scale, Parseval, silence; band dominance for 60 Hz/440 Hz, RMS of a sine, white-noise centroid, impulse-train and click-track onsets, chunking invariance, bit-identical determinism, frame stamping; offline track lookup; runner thread |
| signals/params | `test_signal_bus.cpp`, `test_parameters.cpp`, `test_processor.cpp`, `test_modulation.cpp`, `test_serialization.cpp` | defaults, clamping, soft ranges, duplicates; every chain stage, time-constant accuracy, frame-rate independence, envelopes; route binding errors, all ops, priority, component targeting, master gain, reset; JSON round trips, version/format validation, unknown paths, malformed files |
| scene | `test_scene.cpp`, `test_scene_model.cpp` | mesh generator validity and counts, normals, TRS order and matrix decomposition, projection depth range 0..1, bounds, textures/lights/clear, OrbScene registration/routes/determinism |
| assets | `test_image.cpp`, `test_gltf_loader.cpp` | PNG/HDR round trips, sRGB tagging, error paths; in-memory GLB fixture: hierarchy transforms, vertex data, material factors and texture refs, embedded PNG decode, punctual lights, cameras, bounds, failure leaves the scene untouched, id offsets on repeated loads; Khronos samples when `AVGEN_SAMPLE_ASSETS` is set |
| beat tracking | `test_beat_tracker.cpp` | tempo estimation on synthetic envelopes (120/90/160 BPM, flat input), offline Ellis tracker accuracy on a click track, live tracker convergence, tempo-change following, determinism, reset; AnalysisTrack stamping |
| sources/presets | `test_sources.cpp`, `test_presets.cpp` | LFO shapes and seek exactness, beat sync, ADSR timing, noise determinism/continuity, random sample-and-hold sequences, timeline interpolation and looping, macros, rack JSON round trips, modulators of modulators; preset capture/apply/blend, bank JSON |
| timeline | `test_timeline.cpp`, `tests/integration/test_timeline_engine.cpp` | key insertion and sorting, every interpolation, looping, vector and single-component tracks, apply modes write finals not base, bind/unbind and unknown targets, recordKey, cues and morph progress, JSON round trip and malformed input, determinism; engine: offline keyed values at exact times, routes add on top of automation, beat-based loop follows the click track, cue recalls a preset and morphs, seek re-syncs cues, project v3 round trip, scene swap rebinds tracks |
| project system | `tests/integration/test_project_system.cpp`, migration cases in `test_serialization.cpp`, `test_recent_files.cpp` | relative asset references and full session restore after moving the folder, missing assets as warnings with parameters still applied, composition projects by path or inline, bundle export reopens after deleting the originals, new project resets; v1/v2 documents migrate step by step, too-new rejected, caller's document untouched; recent list order/dedupe/limit/persist/prune |
| offline rendering | `test_render_settings.cpp`, `test_exr.cpp`, `tests/rendering/test_render_job.cpp`, `test_video_writer.cpp` | range/frame-count resolution, pattern and JSON validation, the EXR kind and its default pattern; EXR half/float round trips and error paths; GPU: an exact PNG sequence at the requested size, bit-identical sequence hash on a fresh engine + renderer, bounded stepping and cancellation with partial output, bad settings rejected, video with audio when a backend exists, the readback ring's per-frame hashes equal the synchronous `renderToImage` path over 20 frames, an EXR sequence (readable, brighter than 1.0 in linear light, equal to the sync float readback, byte-identical on re-render); native/ffmpeg video writers probed after writing |
| live control | `test_osc.cpp`, `test_midi.cpp`, `test_control_map.cpp`, `test_audio_input.cpp`, `tests/integration/test_control_engine.cpp` | OSC encode/decode for every type, bundles, truncation fuzz, pattern table, UDP loopback; MIDI byte parser (running status, real-time interleave, sysex), inbox, CoreMIDI virtual source end to end; binding matches, direct scheme, map JSON; capture device (skipped without one); engine: injected MIDI drives routes and parameters, direct OSC sets parameters/signals/presets, real UDP into the hub, project round trip and scene swaps |
| outputs and sharing | `test_output_mapping.cpp`, `tests/rendering/test_output_mapper_gpu.cpp`, `test_window_smoke.cpp`, `tests/rendering/test_texture_share.cpp` | homography/blend maths and JSON; GPU mapper identity/crop/flip/blend/warp with 0 GPU errors; display enumeration; Syphon self-receive through a real client (pixels, stats, burst + resize), NDI skipped without the runtime |
| control follow-ups | `test_midi_clock.cpp`, `test_hash.cpp`, extended control/composition/project tests | MIDI clock tempo with jitter and dropped ticks, engine tempo source; OSC query/feedback over UDP; node parenting; SHA-256 vectors and relinking moved assets |
| procedural geometry | `test_procedural.cpp`, `test_procedural_params.cpp`, `tests/rendering/test_procedural_gpu.cpp`, `tests/integration/test_procedural_engine.cpp` | primitive counts/normals/winding/determinism; every distribution incl. radial orientation modes and spiral end points; hashed variation (same seed same world); transform order; each deformer against known points; stack order; CPU/GPU noise identity; rebuild dirtiness; JSON round trips; parameter registration and apply; GPU: instance coverage, deformer effects, determinism across renderers, 4096 instances with 0 GPU errors, fog; engine: audio route → procedural parameter → rendered frame, offline hash equality, project round trip; benchmark presets |
| ui logic | `test_ui_logic.cpp` | regression: route slider bounds independent of the value (0.2 crash) |
| stress | `test_engine_stress.cpp` (`[device][stress]`) | rapid seeks/param/route/volume/transport edits during live playback; run under ASan and TSan |
| modulation integration | `tests/integration/test_modulation_sources.cpp` | LFO drives the orb without audio, seek exactness, modulators of modulators, project round trip through the engine (sources, routes, presets, values, morph), beat clock from a click track |
| shader format | `test_shader_format.cpp` | header parsing (all input types, passes, defaults, errors), WGSL layout offsets, packing, generated module structure, size expressions, example shaders stay valid |
| shader layers | `tests/integration/test_shader_layers_set.cpp`, `tests/rendering/test_shader_layers.cpp` | parameter registration/packing/reload/remove, project round trip and scene swap; GPU: background colour from an input, post inversion, persistent feedback accumulation, broken shader → error pattern + diagnostics → fixed on reload, engine shader reload |
| particles | `test_particles.cpp`, `tests/rendering/test_particles_gpu.cpp` | parameter registration and rest-relative application; GPU: emission brightens the frame, particles die after their lifetime, disabled systems are skipped, bursts flash immediately and are clamped to capacity; hidden `[.perf]` one-million-particle probe |
| post-processing | `test_post_settings.cpp`, `tests/rendering/test_post_gpu.cpp` | 38 `post/*` parameters register/apply; GPU: bloom spreads light beyond a bright object, zero saturation yields grey, vignette darkens corners, all five tone operators stay in range and differ, DoF softens an out-of-focus edge, camera motion blur smears edges, transient pool reuse and ageing |
| image formation (ADR-037/039) | `tests/unit/test_camera.cpp`, `tests/rendering/test_image_formation_gpu.cpp` | EV100 against hand-computed values, one stop per stop, metering that seeds from the manual EV, converges, respects the EV clamps and reproduces bit-identically over two runs, the analytic circle of confusion and focal-length-to-field-of-view, focus tracking (fixed/point/focal point, rate limit), 20 `camera/*` parameters; GPU: all five tone operators against a CPU mirror at three known inputs, AgX flatter than ACES and keeping the blue channel, manual stops and compensation applied *before* the bloom threshold, automatic metering bit-identical across two runs, bloom energy conservation (1 + intensity, independent of level count), halation red-weighted and anamorphic streaks horizontal, the whole chain deterministic, and the Hyperspace core frame no longer saturated; hidden `[.perf]` 1080p/4K probe (`docs/performance/image-formation.md`) |
| file watcher | `test_file_watcher.cpp` | modified/removed/recreated files, poll interval |
| asset registry | `test_asset_registry.cpp` | path resolve/relativise against a base directory, scene and image caching (same object twice), errors not cached, reload bumps the version and yields a new object, per-sRGB image keys, loaded path listing, clear |
| composition | `test_composition.cpp`, `tests/integration/test_composition_engine.cpp` | nodes of every kind flatten correctly (shared meshes per glTF asset, entities per instance), unique names, node transform/visibility/emissive parameters, root transform, particle node parameters, nested scene parameter prefixes, remove unregisters, JSON/file round trips, nested scene files, self-inclusion and depth errors, malformed JSON, missing asset skipped with a warning, determinism, detach/reattach; engine: `.json` routing by `format`, composition swap keeps audio driving, save then reload |
| scene controllers | `tests/integration/test_gltf_scene.cpp` | GltfScene import + parameter surface + root transform maths; engine scene swap keeps audio driving the new surface; failed loads keep the old scene |
| integration | `tests/integration/test_pipeline.cpp` | synthetic audio → Engine (offline) → scene: bass raises scale, treble raises emissive, RMS raises brightness, onsets pulse impulse, bit-identical across runs, rotation integrates modulated speed, error path |
| texture sharing | `tests/rendering/test_texture_share.cpp` (+ `tests/support/syphon_test_client.*`) | describe/closed-publish rejection; GPU (macOS): Syphon server publishes a solid colour then a gradient from RGBA8 and BGRA8 sources, an in-process `SyphonMetalClient` discovered by name receives both and pixels match within 2/255, stats count frames, close/reopen with a second client, 30-frame burst followed by a size change lands the new frame; NDI: 30-frame burst when the runtime is installed, else SKIP; hidden `[.perf]` publish-cost probe at 1080p |
| procedural geometry (GPU) | `tests/rendering/test_procedural_gpu.cpp` | instances from local `InstanceRecord` grids: pixel coverage grows with 1/8/32/128 instances, frame hashes stable, stats (objects, instances, logical triangles, uploads); world twist amount 0 and a disabled deformer render bit-identically to no deformer, amount 1 changes the hash and moves the silhouette; all five deformer kinds in one stack are deterministic across renderers and contexts and differ between t = 1 and t = 2; 4096 and 5000 instances with 0 GPU errors, re-upload only on `structureVersion`/growth; distance fog pulls a far cube towards the fog colour and density 0 is a no-op; hidden `[.perf]` 1k/10k-instance probe (`docs/performance/procedural-geometry.md`) |
| volumetrics and simulation (ADR-032) | `test_grid_field.cpp`, `tests/rendering/test_volume_gpu.cpp`, `tests/rendering/test_simulation_gpu.cpp` | grid JSON round trip (settings only, never the cell values), validation (resolution, bounds, table budget, sub-step settings), trilinear sampling at cell centres and between them with both wrap rules, a `FieldKind::Grid` field read through `spatial::sample*`, the reference step (injection then advection downwind, diffusion conserving mass, dissipation, Gray-Scott in range); GPU volume: fog off encodes no pass and two fresh renderers hash equal, fog darkens a 40-unit box far more than a 4-unit one, a density field concentrates it, height falloff makes a monotone vertical gradient, identical frames from two renderers and different frames per frame index; GPU simulation: injection + advection within 1e-3 of the CPU reference, diffusion conserves mass within 1%, reaction-diffusion stays in range and non-uniform, two runs give bit-identical buffers; hidden `[.perf]` probes at 1080p (32/64 steps) and for 32^3/64^3 grids |
| rendering (GPU) | `tests/rendering/test_gpu.cpp` | headless context; shader errors with file/line; clear + readback exact; lit cube renders deterministically (hash equal), differs when the scene changes; resize; invalid meshes skipped without GPU errors; image-based lighting from a synthetic sky brightens and tints a rough white cube, skybox shows the sky, deterministic |

Synthetic signals live in `tests/support/synth.hpp` (sine, silence, seeded noise, impulse train,
click track). Test WAV fixtures are generated at test time into the temp directory; no real
recordings are needed.

## Forty-six ways a green suite has lied

Every one of these has happened on this project, most of them on 2026-09-19/20 when several agents
were building concurrently. They divide into **three** families, and the third is the one to read if
you are short of time, because it is the only one the exit code cannot save you from.

- **Family A — the run did not happen as you think** (entries 1-3, 12, 18, 31, 32, 34, 44, 45, 46).
- **Family B — the run happened and you read it wrong** (entries 4-8, 11).
- **Family C — the scan, the filter or the control was looking where the effect could not reach**
  (entries 13-17, 19, 33, 36, 37, 41, 42, 43; 9 and 10 are its older members, from before it had a name).
- **Family D — the ask was malformed** (entries 20-21). Neither a bad measurement nor a bad reading:
  the instrument worked, the probe looked in the right place, and the answer was spoiled by the
  *form of the question* (20) or by the *size of the window* (21).

Families A and B are failures of *reporting*: the run lies about itself, and **the binary's exit
code catches every one of them.** Family C is a failure of *aim*: the run is honest, the exit code
is 0 and correct, and the thing you measured is not the thing you meant. **No exit code catches
those.** They pass every check you would think to run, which is why two of them arrived on the same
night from two agents who never spoke to each other.

### The run did not happen as you think

1. **Stale binary.** A suite that never compiled the test files a merge added passes without
   running them. On 2026-09-18 a post-merge run reported 2,249 cases where a clean build had 2,280.
   It was first blamed on the test glob, but the glob is not the cause:
   `tests/CMakeLists.txt` globs with `CONFIGURE_DEPENDS` (since 2026-09-09), and with the Ninja
   generator every preset uses, every build re-checks the globs and re-runs CMake when a file was
   added, even a build of one target. That was re-verified on 2026-10-14 with CMake 4.0.1 and
   Ninja 1.13.2. The 09-18 mechanism was never established; a binary built before the last merge
   is the likeliest. The guard is the **case count**: a count lower than the last run's is the
   tell, and the assertion total will not show it. When the counts disagree, reconfigure
   (`cmake --preset release`), rebuild and rerun before believing either number.

   **The same thing happens without a merge, on a timescale of minutes.** A suite started before
   your last edit is not a suite of your last edit: the process has the old binary mapped and goes
   on running it however many times you rebuild underneath it. Reporting that run's exit code as a
   guard for the code you are about to commit is this entry with extra steps. If you edit while a
   suite is running, the run is spent — restart it.
2. **Stale object.** Worse, and the binary-level guard misses it. A merge wrote a source in the same
   second the compiler read it, the timestamp comparison tied, and one `.o` was never rebuilt — so
   the binary was *newer than every source* and still contained an old compiled test. It ran against
   new code and **manufactured three plausible failures**, with full `with expansion:` output,
   pointing at a line that is a closing brace, for a test name that no longer exists in the file.
   The tell is that the failure text does not match source you can read. `git clean` the test object
   directory after a merge is cheaper than the check.
31. **A build that compiled nothing you changed, and said exit 0.** `cmake --build && ./tests`
   chained with `&&` looks safe and is not: if the build fails, the shell short-circuits and you
   never run the suite — but if you *piped* the build (`cmake --build ... | tail`) the exit code is
   the pipe's, the build's failure is invisible, and the suite then runs **the previous binary**.
   `agent/tornado` hit both ends of this in one night: a `| tail` that reported 0 for a failed
   build, and later a suite that reported a failure in a test file whose five compile errors meant
   it had never been rebuilt.

   **The tell is a failure whose line number points into code you have just replaced.** If the
   assertion text does not match what is on that line now, you are reading a report about a binary
   that no longer corresponds to the tree. Read the build's exit code off the build, separately,
   before believing anything the suite says.
32. **The shader compiles at LOAD, so a green build proves nothing about WGSL.** C++ errors stop the
   build; a duplicate function in a `.wgsl` file does not exist until `ShaderLibrary` concatenates
   the includes and hands the result to Dawn — at which point the *render* fails with
   `redeclaration of ...` and the build is still green. Merging two branches that each added a
   dispatch arm to `shaders/volume.wgsl` produced exactly that, four redeclarations deep, with a
   clean `cmake --build`.

   So a change to a shader is unverified until something has **rendered a frame** with it. A suite
   that never loads that shader will not tell you, and neither will the compiler.
3. **A log written by somebody else's process.** See the next section; this is the severe one.
34. **An edit script that asserts and writes at the end leaves a partial change that looks
   complete.** The shape is: make N replacements in memory, assert each match count so a silent
   wrong edit is impossible, write the file once at the end. When the *fourth* assertion fires,
   the first three are discarded with it — and the file on disk is neither the before nor the
   after, because some earlier script in the same session did write.

   **The discipline that prevents silent wrong edits is exactly what creates silent partial ones.**
   Three agents hit this on 2026-09-21, twice within an hour by one of them. One instance left a
   `PoseLayerKind` dispatch reading `kind == Foot` while two related edits landed, so every `Reach`
   layer fell through to the additive path and reported **`Solved` with the hand at rest** — an
   unreachable IK target coming back successful.

   The tell is that a change you believe you made is absent while its siblings are present. **The
   fix is structural, not careful: write after every successful replacement, or build the entire
   new content and write once with no assertions between.** Asserting match counts is still right;
   it is the interleaving of assertions and a single deferred write that is wrong.

   Related but distinct from 1 and 2: those are a stale *binary*, this is a stale *source*.

46. **An edit to a shader during the run is in the rest of the run.** Render tests read `shaders/` when they make a
   renderer, not when the run starts, and many make one per picture. On 2026-12-24 a shader saved between the two halves of a
   play-against-seek test failed it once, and it then passed 44 times in a row: it looked like a rare fault in the renderer, and
   a feature was held for it. Unlike entry 1, a rebuild is not needed: saving the file is enough.

   Water tests take `AVGEN_SHADER_DIR=<a copy of shaders/>`, so a run can wait and the tree be worked in; a test holds them to
   it. **The other render tests ignore it and read the tree**, so leave `shaders/` alone while they run, or run them from a
   worktree nobody edits. For a failure that will not repeat, first compare the file times in `shaders/` with the time of the run.

### The run happened and you read it wrong

4. **`FAILED:` with no `with expansion:`** — a killed process, not a failure. `REQUIRE(a == b)` over
   a multi-megabyte buffer kills Catch2 inside the assertion handler (ADR-362). Use `byteDiff`.
5. **A truthful summary above a non-zero exit code.** SIGABRT *after* the summary prints is the trap:
   the summary honestly describes the assertions that ran and the process still died. "Read the
   summary" and "read the exit code" are not redundant — one describes the run, the other the
   process. Capture `$?` explicitly; a pipeline's exit code is the last command's, usually `grep`.
6. **Your own `kill` appears as a named failure.** A SIGTERM you issued yourself shows up as a
   `FAILED:` entry with a plausible test name.
7. **A genuinely flaky test.** `tests/integration/test_ai_control_plane.cpp` races under machine
   load: its wait loop exits on `finished()` and *then* cancels, so a loaded machine completes the
   task in the gap and the state comes back `Completed` where the test wants `Cancelled`.
8. **A `[!shouldfail]` test prints a full `FAILED:` block, with `with expansion:`, on every healthy
   run.** `test_character_lab_slopes.cpp:187` asserts an invariant the engine does not satisfy — the
   file says so — and is tagged so Catch2 expects it. In isolation it reports `1 failed as expected`
   and **exits 0**. This is the "1 failed as expected" in every summary here, and it looks exactly
   like a real failure if you are reading `FAILED:` blocks rather than the summary and exit code.

### The run never started, because of what the test is called

9. **A test whose NAME begins with `--` fails on every `ctest` run and passes by every other
   route.** `catch_discover_tests` registers each case with CTest by passing its name as an
   *argument* to the test binary, and Catch2 parses a leading `--` as a flag. `TEST_CASE("--aov
   shadow refuses ...")` therefore produced, on every single `ctest --preset release`:

   ```
   1/3028 Test #1: unit.--aov shadow refuses the configurations where it would be a constant ***Failed
   Error(s) in input:
     Unrecognised token: --aov
   ```

   while `avgen_tests "*aov shadow refuses*"` passed it with 10 assertions and **exit 0**. One red
   line is enough to stop the whole suite exiting 0, so for as long as it was there, *nobody could
   read `ctest`'s exit code on main and learn anything*. It cost one agent a bisect to establish
   that two unrelated failures beside it were pre-existing, because the exit code could not
   distinguish. Fixed by renaming the case; the flag it is about now sits in parentheses at the
   end. **Do not start a `TEST_CASE` name with a dash.**

10. **A test that crashes a LATER test, and is named as the later one.** The suite reported a bus
   error in `gpu.an area light with no authored range reaches as far as one that has it`. Nothing
   was wrong with that test: the crash was in the hidden `[.perf]` million-particle probe several
   cases earlier, and its cause was a *third* test that built two `SceneRenderer`s where one would
   do — each allocates a shadow atlas, AO targets, a volume grid and a temporal ring, and the file
   already built five. The million-particle pool then had nowhere to go. The tell is that the named
   test passes alone, passes with the suspect beside it, and only dies in the full set; the method
   is to bisect the *filter*, not to read the named test. Cumulative GPU memory makes the victim and
   the culprit different tests, and ctest names the victim.

   **DIAGNOSED, 2026-09-21, and it is NOT the mechanism above.** `avgen_render_tests` takes an
   intermittent SIGBUS, and the cause is in the crash reports, which nobody had opened.
   `~/Library/Logs/DiagnosticReports/avgen_render_tests-*.ips` held **25 of them**, spanning
   2026-09-18 to 2026-09-21, and **every single one has the same signature**:

   - `EXC_BAD_ACCESS`, `SIGBUS`, `KERN_PROTECTION_FAILURE`;
   - the faulting address is **exactly the first byte past the end of a `MALLOC_SMALL` region** --
     `vmRegionInfo` reports `bytes after start: 0` of the reserved space that follows it, in all
     twenty-five;
   - the faulting frame is a Catch2 test body on the main thread, not Metal and not Dawn.

   That is **a heap buffer overrun on the CPU**, not GPU memory exhaustion, and it explains every
   property that made it look mysterious: a small overrun normally lands in malloc's own slack
   inside the same region and does nothing at all. It faults only when the allocation happens to
   sit at the very end of that region's page run. So the crash **moves between runs, is
   independent of the RNG seed, is independent of machine load, and disappears when you replay the
   seed that produced it** -- all of which was measured before the reports were read, and none of
   which pointed at the cause.

   **Read the crash report first.** Four separate sessions treated this as a scheduling or memory
   mystery and took samples; the answer was sitting in a file the OS had already written, and the
   one fact that settles it -- *fault address is one past a malloc block* -- takes a minute to get:

   ```sh
   ls -t ~/Library/Logs/DiagnosticReports/ | grep avgen
   python3 -c 'import json,sys; b=json.loads(open(sys.argv[1]).read().split("\n",1)[1]); \
       print(b["exception"]); print(b.get("vmRegionInfo","")[:600])' <report>.ips
   ```

   **FOUND AND FIXED, same session, by an ASan build.** `-fsanitize=address` named it on the first
   run, in one line of `tests/rendering/test_lighting_lab_gpu.cpp`:

   ```cpp
   CHECK(*std::max_element(falloffProfile(*control).begin(),
                           falloffProfile(*control).end()) > 0.5f);
   ```

   `falloffProfile` returns a `std::vector<float>` **by value**, and it is called **twice**. So
   `.begin()` is an iterator into one temporary and `.end()` an iterator into a *different* one,
   and `max_element` walks from the first vector's start toward an unrelated address in the heap.
   Where that walk crosses a reserved page, `KERN_PROTECTION_FAILURE`.

   Every property follows from that and none of them needed a new theory:

   - **intermittent** -- it depends on where two temporaries land. If the second is at a *lower*
     address, `begin >= end`, the loop ends immediately, and nothing happens at all;
   - **the crash site moves** -- the victim is whoever owns the pages the walk crosses;
   - **seed- and load-independent** -- it is allocator layout, not scheduling;
   - **replaying the crashing seed passes** -- same reason;
   - **one byte past a MALLOC_SMALL region, in all twenty-five reports** -- because that is where a
     forward walk through the heap first meets a page it may not touch.

   **Sampling could not have found this.** Eight full runs, a seed replay, a concurrency arm and a
   load check produced a precise description of the *symptom* and not one step toward the cause.
   The crash report gave the mechanism (a heap overrun) in about a minute, and ASan gave the line
   in about an hour of unattended build-and-run. Reach for both before the third sample.

   ```sh
   cmake -S . -B build/asan -DCMAKE_BUILD_TYPE=RelWithDebInfo \
         -DCMAKE_CXX_FLAGS="-fsanitize=address -fno-omit-frame-pointer" \
         -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address"
   cmake --build build/asan -j 10 --target avgen_render_tests
   ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 tools/gpu-lock.sh ./build/asan/tests/avgen_render_tests
   ```

   It reports `container-overflow` rather than `heap-buffer-overflow`, because ASan's container
   annotations catch the read between `size()` and `capacity()` of the second vector before the
   walk reaches unmapped memory. **A `container-overflow` on a range built from two calls is
   almost always this**: look at whether the two ends came from the same object.

   The general rule, which is not about this suite:

   > **A range needs one object. Two calls that each return by value are two objects**, and a
   > compiler will not stop you building an iterator pair out of them. Name the result.

   The samples below are what sampling got, and they are kept because the shape of the data is
   what a heap overrun looks like from the outside -- worth recognising the next time:

   | run | result |
   |---|---|
   | 1 | 397 cases, 396 passed, 1 skipped |
   | 2 | **SIGBUS** (exit 138), ~300 lines in, after *"A generated tree renders, and renders the same way twice"* |
   | 3 | **SIGBUS** (exit 138), at a **different** point -- a skinning/culling table |
   | 4 | run 2's own seed replayed: **397 cases, exit 0** |

   So: **not seed-determined, not order-determined in any fixed way, and not a function of machine
   load.** Replaying a crashing run's seed passes. A quiet-machine explanation was proposed and
   withdrawn on this data. By the end of the session it was 4 crashes in 8 full runs, one of them
   with a CPU suite running alongside and one with the machine otherwise idle.

   **It predates the fog branch by three days**: fourteen of the twenty-five reports are from
   2026-09-18, before any of this work existed. The victim test varies because the victim is
   whoever owns the allocation that happens to be at the end of a region -- which is also why
   naming the test it died in has never been informative.

11. **A crash prints NO verdict line at all, so a failure grep reports success.** Distinct from 5,
   and the distinction is the whole point: there the summary printed and was honest. Here the
   process dies before Catch2 writes anything, so the log contains **no `test cases:` line, no
   `All tests passed`, and no `FAILED:`** — only `tools/gpu-lock.sh: line 39: 88724 Bus error: 10`
   from the shell. A guard script that counts `FAILED:` blocks and reads the summary therefore
   reports a clean run twice over: both counters are legitimately zero *because nothing ran to
   completion*. That is what happened on 2026-09-20 to the full `avgen_render_tests` run — an
   `=== FAILED ===` section that printed nothing, two zeroed counters, and **exit 138**, with the
   exit code the only dissenting signal. Absence of a verdict is not a pass. If neither
   `test cases:` nor `All tests passed` appears, the run did not finish, whatever else the log says.

12. **A task reported dead whose process is still alive, still holding the GPU lock.** This one
   belongs to the first family — *the run did not happen as you think* — and it is the nastiest
   here because **it is invisible from both ends at once**. A task harness killed the wrapper it
   had launched; `tools/gpu-lock.sh` and the test binary underneath it survived the signal and
   kept running for about five minutes. To the agent that killed it, the task had finished and
   failed, exit 144. To the agent waiting on the lock, the holder was active and healthy:
   `kill -0` succeeded, so the stale-lock reclaim in `gpu-lock.sh` **correctly declined to steal
   it**. Both agents were right about everything they could see, and the GPU sat idle inside a
   held lock.

   The trap is that `trap ... EXIT INT TERM` only fires for the process that installed it, so
   signalling the wrapper does not clean up the child. **The tell is a task reported dead whose
   PID still answers `ps`.** After any killed or failed GPU task, before assuming you released
   anything: `pgrep -fl avgen_render_tests` and read the lock's own `pid` file.

   **And when you go to kill it, do not use a pattern.** Two traps compound here.

   The binary's own command line is **relative** — `./build/release/tests/avgen_tests` — while the
   wrapper's contains the absolute worktree path. So a pattern specific enough to identify *your*
   worktree matches the wrapper and **can never match the child**: parent dead, child running,
   which is this entry arriving in the file that documents this entry. It happened that way on
   2026-09-20.

   Loosen the pattern and it stops identifying an owner at all. On a machine with four agents in
   four worktrees, `ps -Ao pid,comm` prints the **identical string** for every one of them, because
   they are the same binary built from the same relative path. One such sweep had five candidates
   and **three belonged to other agents**, including a suite three minutes into a verification run.

   **The working directory is the only thing that distinguishes them.** Resolve it per candidate
   and kill by PID:

   ```sh
   for pid in $(pgrep -f tests/avgen_tests); do
     cwd=$(lsof -a -p "$pid" -d cwd -Fn 2>/dev/null | grep ^n | head -1)
     case "$cwd" in *my-worktree*) kill -TERM "$pid";; esac
   done
   ```

   `pkill -f` is not a targeting mechanism on a shared machine. It is a coin toss weighted by who
   happens to be running.

18. **The exit code you read was the tooling's opinion, not the binary's.**

   Twice in one session a harness running a test binary reported an exit code that disagreed with
   what the binary did. Once it reported **failure (144)** for a run whose process was still alive
   and still holding the GPU lock — the wrapper had been killed and the child kept going (entry 12
   is that incident from the lock's side). Once it reported **success (0)** for a run whose own
   summary said `1 failed`.

   Both directions are dangerous and **the second is worse, because it is the one that gets a defect
   committed.**

   So the guard is narrower than "read the exit code":

   > **Read the exit code the binary itself returned, not the one the tooling reports about the
   > binary.**

   In practice: capture `$?` immediately after the binary, in the same shell, and write it somewhere
   you will read — `./build/release/tests/avgen_tests …; echo "EXIT=$?" >> log`. A wrapper's status,
   a task runner's summary and a CI widget are all reports *about* the run and can each be wrong
   about it. And because a crashed Catch2 run prints **no verdict line at all** (11), `EXIT=` and the
   presence of a summary have to be read **together**: an exit code with no summary is a crash, and
   a summary with a disagreeing exit code is a tooling fault — **neither is a pass.**

   This is not about any one harness; it is structural to anything that wraps a process.

   **And capturing `$?` straight from the binary is load-bearing wherever it already happens.** It
   is usually not written down as a requirement, so a later cleanup that wraps an invocation "for
   consistency" silently removes the only reason the result can be trusted, and nothing announces
   it. Same shape as three divergent copies of one conversion: a property everything depends on,
   recorded nowhere, preserved by luck.

### The scan, the filter or the control was looking where the effect could not reach

13. **Command-line matching counts the watchers as workers.** `pgrep -f "avgen_render_tests"`
   returned **8 matches, every one of them `/bin/zsh`** — shells whose command lines merely quoted
   the binary's name, including the pollers that were checking whether the machine was busy. The
   machine was idle. `pgrep -f` matches the whole command line, so any script that *mentions* a
   binary counts as running it, and a loop that checks for contention is itself the thing it finds.
   **`ps -Ao pid,comm` shows the actual executable** and is the only honest check. This was nearly
   reported as GPU contention, and separately caused one agent to misread its own output.

14. **A Catch2 spec containing a comma silently excludes nothing, and says nothing.** Excluding a
   case by name:

   ```
   '~a star field is sparse, and its cells do not show'   ->  394 matching test cases
   ```

   — the full suite, no exclusion, no error. **The comma is a spec separator**, so that parses as
   `~a star field is sparse` *plus* ` and its cells do not show`, and the tail is an **inclusion**
   pattern that matches everything else. An attempt to exclude three cases returned 392 where 391
   was wanted: two names took, the comma'd one nullified itself, and the count was quietly wrong in
   the direction that still looks controlled. **Prefer tags to names** (`~[cosmic]` gave exactly
   391) and **verify with `--list-tests` before spending GPU time on a filtered run.**

15. **A `git grep` census that does not understand its own input.** A word-level scan for `"vortex"`
   returned **eight files**; the answer was **two**. Six of them carry `spatial::FieldKind::Vortex`,
   a vector field that drives particles, which shares an English word with the atmospheric effect
   and nothing else. Acting on the eight — "strip the vortex block from these files" — would have
   deleted motion fields from six scenes **and looked like a clean edit.** Parse the structure, do
   not grep the noun; the fix was twenty lines of `json.load` walking `atmosphericEffects`.

16. **A teeth-check that passes because a *second* mechanism masked the fault.**

   `AVGEN_HEIGHT_CENSUS`/ADR-483. A cache entry was guarded against a rebuilt map by two independent
   mechanisms: the map's identity was in the entry's **tag**, and it was also folded into the
   **hash index**. The stale-map test was checked for teeth by removing the identity from the tag —
   and the test **passed**, and was one sentence from being reported as verified. It passed because
   the index still sent a rebuilt map's coordinate to a different slot, so the stale entry was never
   consulted. Only removing the identity from the index *as well* produced the failure: 174 stale
   heights of 4,225, exit 42.

   This is worse than "a probe that cannot fail proves nothing" (ADR-182), and less obvious: **the
   probe can fail, and does fail, but not for the reason you are testing.** It certifies a mechanism
   that is not the one carrying the safety. A later reader who removes the index hashing as a
   simplification, trusting the tag, gets a green suite and a cache that returns confidently wrong
   values.

   **Defeat every mechanism that could mask the fault, together, not one at a time. If you cannot
   name all of them, you do not yet know which one your test is checking.**

17. **A reachability control that reports a dead knob, because it sampled where the knob does
   nothing.** A per-field probe reported `cloudWidth` "moved 0 of 80 samples" and looked exactly
   like the silently-dead control ADR-460's parity work exists to catch. The knob was live. The
   cloud's interior is a **plateau**, and the sample spread had been built from the *funnel's*
   radius while the cloud is four times wider — so every sample sat inside the plateau, and
   **widening a plateau moves no point already on it.**

   The general form, and it is the same defect as 16 from the other side: a control that cannot move
   at all is caught by ADR-182, but **a control that moves, fails on demand, and is nonetheless
   aimed at the wrong region or the wrong mechanism passes every check you would think to run.**
   When a reachability probe reports zero, suspect the sample domain before the knob.

33. **A fixture at a boundary of its own valid range measures the boundary, not the feature.**

   A foot-lock probe reported the lock doing nothing: the held foot and the free foot came out at
   the same place, on every arm, reproducibly. The lock was correct. The **test rig's leg was
   straight at rest** — two segments spanning exactly their own combined length — so a leg with
   zero slack put every horizontal lock offset out of reach, the IK solver clamped, and the probe
   faithfully measured the clamp.

   Nothing was wrong with the code, the assertion or the sampling. The *fixture* sat on a singular
   configuration of the thing it was exercising. A straight leg is to an IK solver what a plateau is
   to a noise field (17) and what a funnel-sized spread is to a cloud four times wider: a place
   where the mechanism has no authority, so the feature cannot show up however correct it is.

   **The general form: ask what range your fixture's own parameters are valid over, and whether it
   is sitting at an end of it.** A rig with 0.055 of slack measured the lock immediately. The tell
   is the same as 13 and 17 — a confident, reproducible zero — and the instinct that catches all
   three is to suspect the fixture's domain before the feature.

   **The same entry, in time rather than in parameters.** An attention tie-break test drove 300
   frames — five seconds — against a selector whose attention hold is four. It crossed the hold,
   caught a legitimate refractory release, and reported it as *reordering thrash*: a real mechanism
   firing, attributed to the mechanism the test was named after. Shortened to three seconds, inside
   the hold, it measured the thing it claimed to.

   So the form generalises: **a fixture that spans more than the mechanism under test will measure
   whichever mechanism fires first.** A boundary can be in a parameter (a straight leg), in a
   sample domain (a plateau), or in a *duration* — and the third is the easiest to miss, because
   running a test for longer feels like more evidence rather than less.

   **The fifth instance, and the mechanism was not even running.** A balance-margin arm removed a
   lean layer's 20° cap and asserted the lean grew. At the default gain that lean is **6.1°** — so
   the cap never engaged, removing it changed nothing, and the assertion measured a limiter that
   was not participating. Turning the *gain* up is what makes the margin fall. The same week, a
   lookahead of exactly 1.0 s reached exactly *to* a corner and never past it, so a right angle
   read as zero degrees.

   **The sixth, and it is in the sample points rather than the fixture.** A coverage/cost knee was
   measured at 4 and 16 variants when saturation is past 16, because the generator skips targets it
   has already covered. The flat part of the curve was sampled and the conclusion drawn was that
   there is no curve. **Measuring a knee means sampling where the knee is** — and the check is the
   same as the others: what would have to be true for the phenomenon to appear in this window?

   **The seventh is specific to this engine and worth the extra line.** On a **detached** IK chain
   (ADR-543) the three joints are posed independently, so `solveTwoBone` reads its bone lengths
   from the *current pose*. A fixture that posed the tip without moving the mid therefore shortened
   the limb it was about to ask the solver to extend — the second bone read 0.430 against its rest
   0.626, total reach fell below the target distance, and the solve clamped. **The fixture was
   asking for a leg the fixture had just shortened.**

   That one has a product-side corollary worth knowing: any layer that moves a tip without moving
   its mid changes what a later IK solve believes the limb is. On an ancestor chain this cannot
   happen, because rotations preserve bone length; on a detached one it is routine.

   **This is the only entry here that is engine-specific rather than a general testing hazard**, and
   it exists solely because detached chains do (ADR-543). The general lesson still transfers: when
   a property holds *by construction* in the common case, a fixture exercising the uncommon case
   can violate it without anything complaining — and the property you relied on is the one nobody
   thought to assert.

   Seven instances now, in seven different clothes: a parameter at its boundary, a sample domain on a
   plateau, a duration spanning two mechanisms, a lookahead landing on the feature it was meant to
   see past, a mechanism with no authority at the default values, sample points that miss the
   phenomenon entirely, and a fixture that changed the very quantity it was about to measure. **The fix is the same one
   every time: ask what would have to be true for this mechanism to matter, and put the fixture
   there.** Not "does the code run" — *does the thing I am measuring have any authority at these
   values.*

19. **A minimum is robust to contention ARRIVING and defenceless against the machine getting
   quieter.** ADR-170 says "report minima over repeats, never means" and stops, which reads as
   though minima solve contention. They solve **one direction** of it.

   A minimum survives load *arriving*, because interference only ever adds time and the floor is
   untouched. It has no defence at all against the load *falling*: then the floor itself moves down,
   and an arm measured later wins for nothing. **Sequential arms plus a load that decreases is the
   exact shape that produces a clean, monotone, entirely wrong ladder** — and it announces nothing,
   because every individual number is a real minimum honestly measured.

   Measured on 2026-09-20: a five-rung per-slot cost ladder, run as sequential blocks minutes apart,
   came back `5.05, 5.51, 6.03, 4.52` — three rungs of believable per-slot cost and then a fourth
   slot apparently *cheaper than none*. A separate arm design with a third of the samples had shown
   the same anomaly at the same rung. The explanation was that a second agent had gone from blocked
   to working partway through, so the last two arms were measured on a quieter machine than the
   first three.

   **The repository already encodes the fix and refuses to let you skip it.** `--ab` interleaves
   baseline and arm inside ONE process and reports drift — it voided a run that same evening with
   *"baseline 13.83 ms in the first half against 21.17 ms in the second; this run measured two
   machines rather than two arms."* ADR-460's method is "minima of 3-4 **interleaved** repeats". The
   word doing the work in that sentence is *interleaved*, not *minima*.

   **Interleave, or pair each arm with a baseline taken in the same conditions.** A number measured
   against a baseline in the same run is worth more than four numbers measured in sequence, and on a
   machine several agents share it is the only kind worth quoting.

   **A paired delta's SIGN is the robust quantity; its magnitude is not.** In the run above, the rep
   that went out under load 49 came back at less than half the other two reps' magnitude — and the
   same sign. So a contaminated rep should be read for **agreement in direction first**, and only
   then for size: a spread of 0.99 across three reps is one noisy rep among three, not evidence
   against the effect. This also gives a discard rule that can be stated in advance, which is what
   makes a discard honest rather than convenient: **discard on sign disagreement, never on spread.**

   **And it invalidates controls, not just ladders.** The same session produced a clean-looking
   refutation of a hypothesis — an arm at 4.65 ms against a 5.05 ms baseline — which was itself
   measured sequentially. Under interleaving that baseline reads 5.11 to 6.16, so the comparison
   never meant anything and the "refutation" had to be withdrawn. **When you find that a
   measurement was sequential, re-examine every conclusion drawn against it**, including the ones
   that argued against your own hypothesis. Those are the ones you are least likely to re-check.

   **Both halves of this are shared-machine rules and one is useless without the other.** The
   measurer owes: *a window is a promise about a duration, so say how long the measurement is* — it
   is the measurer who knows a five-arm ladder is not a paired A/B. The coordinator owes: *ask how
   long before granting a window, and say unprompted when the machine changes* — an agent going
   from idle to compiling is a fact the coordinator has and the measurer does not.

### The question was the wrong shape

20. **A yes/no prediction about an effect that has a size will be answered, and the answer will not
   contain the size.**

   A hypothesis — *the transmittance early-out is why four media cost less than one* — was tested
   with a control whose prediction was stated in advance as a **binary**: "four media at matched
   optical depth must cost MORE than one." The control came back cheaper, so by the letter of the
   prediction the hypothesis was **refuted**, and it was reported that way.

   The magnitudes said the opposite. Four media at full density were **−1.16 ms** against one; at
   matched depth, **−0.24 ms**. **Diluting removed 79% of the effect.** The early-out was not
   present-or-absent, it was *four fifths of the answer* — and a prediction shaped as a yes/no has
   nowhere to put a proportion, so the result arrived with four fifths of its content discarded.

   Nothing was wrong with the instrument, the arms or the hypothesis. **The question was wrong.**
   That makes this its own family: entries 13-19 are measurements that were misleading, and this is
   a measurement that was fine and a *question* that could not receive its answer.

   **When the mechanism has a size, state the prediction as a magnitude.** "Matched depth removes
   most of the saving" is falsifiable, and it can also come back "removes 79%", which is the result.
   "Costs more" can only come back yes or no, and both are wrong here.

   Corollary worth the line: a refutation you were *expecting to lose* is the one to re-read before
   reporting. This one refuted a hypothesis its author believed, which is exactly when the letter of
   a prediction is most likely to be taken at face value.

21. **A window too small for the quantity to exist in it returns a phase dressed as a statistic.**

   A macro-detail term was built to be mean-preserving -- `1 + amount * (n * 2 - 1)`, whose mean is
   exactly 1 when `E[n]` is 0.5 -- and the test that checked it **failed at +7.1%**. The code was
   right. The test averaged the field over a fog bank's interior, **a region comparable to the
   noise's own period**, so there were only a few periods in it to average and what came back was
   *where the bank happens to sit in the noise*. Measured properly across many periods, `E[fbm3]`
   is 0.50044 and the term's mean is **1.00089** -- a 0.09% shift, not 7.1%.

   **A mean is a property of a form over many periods; asking for it over one period returns a
   phase.** The same applies to any low-frequency or periodic quantity: variance, RMS, a duty cycle,
   a grain figure over a window narrower than the structure it is measuring.

   **And it reproduces, which is what makes it convincing and wrong.** The phase is deterministic,
   so the bad number is stable across reruns and survives every check that looks for flakiness. It
   is not noise. It is the right calculation over a window in which the answer does not exist.

   Count the periods in your window before you trust a statistic taken over it.

22. **Adding a dispatch silently invalidates every probe written against the pre-dispatch path.**

   A reachability probe names a field. When a kind is given its **own** density function, every test
   that sampled the shared one goes on passing *while asserting about a field nothing calls for that
   kind*. **The probe does not break — that is the whole problem.**

   Measured on 2026-09-20, after `shaders/fog.wgsl` gave the fog bank its own field: **three** probes
   in one file were mis-aimed, not the one that was noticed. The worst was the one guarding a
   *shipped fix* -- a defect that had survived in three places and been fixed with a break
   demonstration -- whose fog assertion was against the vortex's envelope. **From that commit
   onward the fix's claim was untested and passing.** A fix for an invisible defect, made invisible
   again by an architecture change, with a green suite throughout.

   **The audit is two greps and the intersection is the suspect set:**

   ```sh
   grep -rln 'sampleVortex\|vortexShapeAt\|packVortex' tests/   # calls the old field
   grep -rln 'VolumetricFog' tests/                              # constructs the dispatched kind
   ```

   | file | old-field calls | builds the kind | verdict |
   |---|---|---|---|
   | `test_fog_bank.cpp` | 9 | yes | **three cases mis-aimed** |
   | `test_field_bus.cpp` | yes | no | clean |
   | `test_vortex_parity_gpu.cpp` | yes | no | clean |
   | `test_effect_conformance.cpp` | 0 | yes | clean |
   | `test_effect_registry.cpp` | 0 | yes | clean |

   Run it **when you add the dispatch**, not when something looks wrong -- nothing will look wrong.
   And note which half each party got right: the prediction that only one *kind* was affected held;
   the guess that only one *case* was affected came from the instance that was tripped over rather
   than from a search, and was wrong. **A boundary is measured, not estimated.**

23. **Two kinds that agree on a lane are not a dispatch, and production code has no suite to go
   green.**

   Entry 22 is that hazard in *tests*. The same session found it in shipping code, and it is worse
   there because there is no summary line to misread -- the program simply does the wrong thing.

   `MediumSlot` was made per-kind: each kind gets its own packer, its own density function, its own
   lane meanings. What was not done was audit the **readers**. Within an hour of a third kind
   existing, three shared accessors turned out to be still assuming the first kind's layout: a wind
   hook writing a field the third kind does not store, three coefficient helpers reading `lane(1).w`
   as an extinction when on the third kind it is a radius control (tens, not hundredths), and a
   reserved lane that a sixty-one-float block landed on.

   **The reason none of it surfaced in the preceding day is that the first two kinds happened to
   agree on every lane those sites read.** Two implementations of an interface that agree are one
   implementation with two names; the disagreement is the control, and **the third case is the
   first one that can fail.** If you are generalising a layout, a protocol or a schema, the second
   instance does not validate the generalisation -- it is usually built by copying the first.

   The general form: **when you make a layout per-kind, every reader of that layout is a call site
   to audit, not just the probes.** Grep for the lane index, not for the feature name -- the
   feature name is what the mis-aimed reader does *not* mention.

   And all three presented the same way, which is why they are expensive: right shape, slightly
   wrong appearance. **A defect that survives because it is plausible is the costly kind** -- it
   gets tuned around rather than found. "Renders as a comet" is a bug someone fixes in a minute.

24. **A constant that was derived from one function and is still right under another is a
   coincidence, and the control that ends the coincidence is the one nobody moved.**

   A ray march clipped each medium to a bound of `3 * thickness` vertically. That is where a
   GAUSSIAN ends, and it was written when the field's vertical profile was one. The profile was
   later replaced by an exponential at an artist-controlled rate -- and the bound was not
   revisited, because at the control's DEFAULT the old constant still left only 0.37% of the
   column outside. It was right, for a reason that had stopped existing.

   At the control's low end it left **56%** of the medium outside its own bound. The same bound
   was short horizontally by a factor of `bankLength`, which is 1 by default and 6 at the top of
   its slider: **71%** of peak density outside, at a setting an artist reaches by dragging.

   Two things make this family hard to catch and worth its own entry:

   - **it is invisible at every default**, so it survives any amount of ordinary use, and the
     arms and screenshots accumulated while it is invisible become evidence that it is fine;
   - **the failure is a quieter version of the thing working.** Nothing errors. The medium is
     still there, still soft-edged, still the right colour, and simply smaller than the number
     that was typed. The artist concludes the control is weak and tunes around it.

   **The check is to put the claim and the thing it claims about in front of each other.** A bound
   is a claim about the support of a field, so sample the field and assert containment -- and add
   the assertion that stops the first one being satisfied by giving up, because a bound of infinity
   contains every field perfectly. Two halves: *nothing dense outside it*, and *it is not much
   larger than what is inside it.*

   Generalises past bounds. Any constant chosen against a distribution -- a threshold, a budget, an
   epsilon, a cache size, a step count -- is invalidated by a change to that distribution
   (ADR-389), **and it will keep passing until someone moves the control that makes the two
   distributions differ.** When you replace a function, grep for the constants that were sized
   against the old one. They do not announce themselves.

25. **A GPU suite reads its shaders from the source tree at RUN time, so editing a `.wgsl` while
   one is running makes the whole run say nothing.**

   Done on 2026-09-21, by me, an hour after re-reading the entry about editing `tools/gpu-lock.sh`
   while instances held it. The suite was started, then `shaders/particles.wgsl` was edited while
   it ran. `ShaderLibrary` loads from `AVGEN_SHADER_SOURCE_DIR` when a case asks for a module, so
   cases that ran before the write compiled one version and cases after it compiled another.

   **The run came back green, 397 cases, exit 0.** That is what makes it worth an entry rather
   than a note: there was no symptom. A mixed run is not "probably fine" -- it is a run in which
   no case can be attributed to a version of the tree, including the green ones, and a pass under
   those conditions is exactly as uninformative as a failure.

   The rule is narrower than "do not edit while tests run", because a C++ edit is harmless -- the
   binary is already linked:

   > **A running binary's inputs are frozen only if they were compiled into it.** Shaders, scenes,
   > assets and config files are read when a case asks for them. Anything the suite loads from
   > disk is live for the whole run.

   Discard the run and start it again. It costs one suite; arguing about which half of a mixed run
   to believe costs more, and believing it costs more still.

   **And the same hour, the same mistake one layer up.** While the replacement run was going, this
   very entry's companion note was written into `tools/gpu-lock.sh` -- the script that run was
   executing. Bash reads a script incrementally by byte offset, so inserting five lines above the
   offset it was holding shifted everything after it, and the wrapper died with

       tools/gpu-lock.sh: line 89: syntax error near unexpected token `('

   *after* the binary had finished and printed `397 cases | 396 passed | 1 skipped`. The file was
   restored from `git` within about thirty seconds, so the lock was not wedged this time -- but the
   run's captured exit code was **2, from the wrapper**, against a summary that said everything
   passed. Which is the header's own rule arriving as a live example: **an exit code that disagrees
   with the summary is a tooling fault, and neither of them is a pass.** The run was re-taken.

   Two corollaries worth more than the incident:

   - **`pgrep -f` matched only the orphaned waiters.** The "is anything running?" check came back
     with four processes and all four were `until ! pgrep -qf "avgen_render_tests"` loops from a
     session two days ago, matching their own command lines and therefore immortal. The idle
     machine looked busy. Match the binary's PATH and exclude the shell wrappers:
     `ps -Ao pid,command | grep 'build/release/tests/avgen_render_tests' | grep -v 'zsh -c'`.
   - **After editing a shell script, `bash -n` it.** It costs nothing and it is the difference
     between finding a syntax error now and finding it in the exit code of somebody's suite.

26. **`git checkout -- <file>` to undo a break demonstration silently deletes the uncommitted work
   in that file, and everything still builds.**

   A break demonstration edits a file, runs the suite, and restores it. Restoring from a scratch
   copy is correct. Restoring with `git checkout --` restores it to **HEAD** -- which is not where
   it was, if the file also carried an hour of uncommitted work.

   Done on 2026-09-21. Four artist rows and a packed lane went back to HEAD, the build succeeded,
   the tests that did not cover the reverted lines passed, and the next edit -- which anchored on
   one of the deleted lines -- **silently did nothing**, because `str.replace` with no match is a
   no-op. Two layers of silence: the revert and then the failed patch.

   **What caught it was a count taken from the code**: `grep -c 'storedFloat("'` came back 9 where
   the change should have made it 12. The registry's block-size assertion would have caught it at
   the next suite too, but the grep caught it one minute after it happened instead of forty.

   Three habits, in the order they pay:

   - **restore from a scratch copy, never from `git`**, when a file has uncommitted work:
     `cp file $SCRATCH/file.bak` before the break, `cp $SCRATCH/file.bak file` after;
   - **assert on every scripted edit.** `assert old in t` before `t.replace(old, new)` turns a
     silent no-op into an immediate failure, and the one replacement in that batch written without
     an assert is the one that vanished;
   - **count the thing you changed, from the code, after changing it.** It is the same move as
     re-deriving a test's expected number from `grep -c` rather than from the red output, and it
     catches a different failure: not "the test now agrees with the code" but "the code is not what
     I think it is".

27. **A census of "what the project ships" is answered in part by the project's own instrumentation,
   and two people running "the same census" will get different numbers.**

   `examples/` holds **119 tracked `_`-prefixed JSON files**, 30 of them `*.scene.json`, written by
   several agents' diagnostic tooling and committed. Any `grep -rl` over `examples/` finds them. A
   question like *"how many shipped scenes use X"* therefore has its answer inflated by the arms
   somebody generated while measuring X -- which is the measurer contaminating the measurement, in
   the one place nobody looks for it because the files look exactly like data.

   **It happened twice in one session, and the second time it happened to two people at once.**
   First: a claim that no shipped scene contained a fog bank, published with a command that
   returned 52 rather than 0, because the filter that made it true lived in the analyst's head.
   Then: two people ran a corrected census of the same question and got **120 / 57 / 57 / 0**
   against **90 / 30 / 23 / 1**. Neither was wrong. They differed on two axes that neither command
   made visible:

   - **what counts as shipped** -- all tracked scenes, or only the ones that are not probes;
   - **what counts as using a feature** -- the key is present, or its value is non-zero. `"x": 0.0`
     has the key and does not use the thing.

   Three rules, and the third is the one that actually holds:

   - **exclude probe files explicitly and say so in the command**, not in the sentence around it;
   - **state the predicate.** Presence and non-zero are different censuses and both are true;
   - **put the census in a file and cite the file.** `tools/fog_law_census.py` takes both axes as
     flags and prints the branch, the scope and the predicate above its numbers. A figure in a
     document that a reader cannot reproduce without the author's shell is a figure that will
     eventually be disbelieved -- **and it will be disbelieved for a reason that has nothing to do
     with its subject**, which is the expensive part.

   The general form, which is not about scenes: **when your tooling writes artefacts into the same
   namespace as the thing it measures, every later measurement of that namespace is contaminated
   until somebody notices.** Name them so they can be excluded, and exclude them in the command.

28. **A parity test covers the terms it reads. Add a term to the pair and it silently stops being
   a pair.**

   `test_fog_parity_gpu.cpp` compares a shader against its CPU twin over the same packed bytes, and
   it existed because the two once drifted for ten minutes (entry in ADR-565). A new term was added
   to both sides, and the shader's half was then deliberately broken to demonstrate the failure --
   **and the test passed.** It compared four quantities and the new one was not among them.

   Nothing about the test had changed; it was simply answering the question it had always answered,
   about a pair that had grown a fifth member. **The gap opens at the moment the feature lands, and
   it opens silently, because a parity harness has no way to know what it is not reading.**

   Two habits:

   - **when you add a term to a transliterated pair, add an assertion for it in the same edit.**
     Not the same day -- the same edit, the way a new `case` goes in with its `enum` value;
   - **break the new term and watch the parity test fail before you believe it covers it.** That is
     ADR-182 applied to the test you did not write, and it is the only step that would have caught
     this. The break was being run for a different reason and the pass was the surprise.

   Generalises to any harness with a fixed output shape: a golden-image test whose mask excludes
   the new region, a round-trip test whose field list is written out by hand, a conformance table
   with a row per property. **The harness's shape is a claim about what the thing has, and the
   thing grew.**

29. **Running the CPU suite and the GPU suite at the same time breaks both, and one of the ways it
   breaks them is a DETERMINISM failure.**

   Measured 2026-09-21. Run concurrently on an idle machine:

   - `avgen_tests` died with `EXC_BREAKPOINT` / `SIGTRAP` inside
     `CVPixelBufferPoolCreatePixelBuffer`, in the video-writer case -- **exit 133, no verdict
     line**. CoreVideo's pixel-buffer pool is a system resource and the GPU suite was competing
     for it;
   - `avgen_render_tests` failed `CHECK(a == b)` in
     `test_procedural_examples_gpu.cpp` on `examples/worlds/worlds.json`: **the same project
     rendered twice, through two fresh engines, produced two different sequence hashes.**

   Run one after the other, the same binaries on the same tree: **2841 cases exit 0, and 401 cases
   exit 0.**

   **The second failure is the one that matters, because it falsifies a claim this repository was
   working from.** `render_arms.sh` carried the header *"no gpu-lock (ADR-170 binds TIMING, and
   pixels are deterministic under contention -- ADR-360)"*, and the practice of rendering image
   arms without the lock rested on it. Pixels were not deterministic under that contention. Whether
   the mechanism is contention itself or an intermittent that contention made likely is **not
   established from one trial each way** -- and that ambiguity is the point: *running them together
   removed the ability to tell.*

   So the rule is not "it is slower", it is:

   > **ADR-170's lock is about the GPU, and the CPU suite uses the GPU.** It encodes video, and it
   > goes through the same system frameworks the render suite does. Serialise them. A run taken
   > while the other suite is up is not evidence, whichever way it came out.

   And the uncomfortable corollary, which is why this is an entry rather than a note: **the green
   runs taken that way were green, and they were also unsound.** A pass under a method that can
   produce a false failure can equally produce a false pass, and nothing in the output distinguishes
   them.

   **But do not re-take everything -- re-take the class where a false PASS has a mechanism.**
   Contention perturbs timing and resources: it causes crashes, allocator pressure and
   nondeterminism, and all three push a run toward *failing*. For an ordinary value assertion --
   a bit-identity check at defaults, a luminance ratio, a parity comparison -- a competing suite
   has no way to make a false assertion come out true. Those greens are **unproven but not
   suspect**.

   The exception is **determinism**, because that is precisely the property contention perturbs: a
   quiet perturbation could have gone the other way and let a real nondeterminism pass as a match.
   So the re-take list is *every GPU assertion whose subject is reproducibility or bit-identity*,
   and nothing else. Here that was 44 cases, taken three times sequentially: 23060 assertions each
   time, exit 0 each time.

   One more thing to watch in the verdict line: **the SKIP count.** A GPU context that fails to
   create under contention makes a case skip rather than fail, and a skipped case is not a passed
   one. Ours held at 4 across every run, which is what says nothing was silently dropped.

   Two traps met while assembling that re-take list, both worth the line:

   - **the filter is comma-separated and a test name contained a comma.** `A generated tree
     renders, and renders the same way twice` split into two specs, neither matching, and the
     filter quietly selected 42 cases instead of 43 -- family C, in the tool used to investigate
     family C. Use a trailing `*` for any name with punctuation, and **count the selected cases
     before running them**;
   - **`^test cases:` is not printed when everything passes.** Catch2 prints `All tests passed
     (N assertions in M test cases)` instead, so a guard that greps only for `^test cases:` reads
     0 verdict lines on a perfect run. Grep for both.

   **Amended 2026-12-07 (ADR-2390): the whole CPU suite no longer needs the lock; 74 cases and the GPU suite do.** The
   control trial ran the 101 GPU determinism cases (every case whose subject is reproducibility, selected by name and by
   `[determinism]`) and the Liminal, Cel and ARL 10:12 renders (60 frames, 960x540) alone, twice, and again twice while
   the untagged CPU suite looped in 4 niced shards: the same 51,216 assertions, 0 failures, 0 skips and identical frame
   md5s every time (and again beside the `[video]` cases, which did not reproduce the 09-21 crash either, so the original
   mechanism is still not established). `avgen_tests` links no Metal, Dawn or wgpu symbol (`nm -u`), and a source grep
   finds no device creation. The cases that DO touch CoreVideo, CoreAudio, CoreMIDI or assert a wall-clock budget carry
   `[needs-lock]` (video writer, `[device]`, `[performance]`, `[perf]` and four more): run `tools/gate/cpu-suite.sh
   unlocked` freely, and `locked` plus the GPU suite inside a hold. `tools/gate/cpu-suite.sh plan` proves the split adds
   up (it refuses otherwise). If a GPU result ever differs beside an unlocked CPU run, put the suite back in the lock.
   A wall-clock failure in an unlocked run is re-run alone inside a hold before it counts.

30. **A tolerance is a proxy for a property. When a feature lands that the proxy forbids, the
   feature working looks exactly like the defect.**

   A case called *"a fog bank is filled to its own axis"* guarded a real defect -- a 200 m hole in
   the middle of a 900 m bank, inherited from a cyclone's eye. It guarded it by sampling outward
   from the centre and requiring every sample **within 2% of the axis value**, which was a fair
   proxy while the field was `rim * profile`.

   Then a density response curve landed, and a bank *should* fall away faster than 2% by half a
   radius. **The new feature working was indistinguishable from the old defect returning**, and the
   case failed against correct code.

   The repair is not a wider tolerance. **A hole means the centre reads LOWER than a point further
   out**, so the case asserts that -- the axis is the maximum -- plus a control that the bank is
   not simply empty. That form cannot be broken by any legitimate change to how fast the density
   falls, because it is the property rather than a symptom of it.

   The same case was wrong two more ways for the same underlying reason, and both are worth
   recognising:

   - **it sampled where the thing was not.** The probe ran at `y = 0`, and a control that slides
     the densest layer between a bank's floor and its top put that layer a thickness *below* the
     centre for three of ten presets. It computes the layer from the control now;
   - **it measured along an axis whose length a preset owns.** Two neighbouring assertions sampled
     a fixed multiple of the radius along the *long* axis to prove the field ended -- which stops
     being outside the shape the moment somebody tunes the length. They use the short axis, whose
     extent no control moves.

   The generalisation, which is the whole of this document in one line: **a test encodes a claim,
   and a proxy encodes a claim about a claim.** When the thing under test grows a feature, the
   proxy is the part that silently stops meaning what it meant -- and it fails *loudly against
   working code*, which is the good case. The bad case is the same drift in a proxy that stays
   green (entries 22, 28): the harness that quietly narrowed, and the parity test that stopped
   covering a term.

   **Ask of every tolerance: what property is this standing in for, and can I assert that instead?**
   Usually you can, and it is usually shorter.

**So `grep -c FAILED` is not a failure count, and neither is its absence.** Two of the cases above
put a well-formed `FAILED:` block into a perfectly healthy log, and one puts *nothing at all* into a
log of a process that died. Read the **exit code first, the summary second, and `FAILED:` blocks
only as a pointer to what to go and look at** — not the other way round.

**The exit code is the only check that catches every entry in families A and B** — but it has to be
**the binary's own**, not a wrapper's report of it (18). Every other signal there — the summary, the
`FAILED:` blocks, the assertion counts — is a convenience that some entry above defeats. Capture
`$?` immediately after the binary, in the same shell: a pipeline's exit code is the last command's,
which is usually `grep`, and `grep` is delighted to find nothing. Then read it **with** the summary,
because an exit code and no summary is a crash and a summary disagreeing with an exit code is a
tooling fault, and neither is a pass.

**And it catches nothing in family C, which is why that family is the dangerous one.** 13 through 17
all exit 0, print a truthful summary, and report a number that is not about what you think it is
about. There is no signal to read, because the run was honest; the aim was wrong. The only defences
are structural, and they are cheap:

**The headline's first confirmed save was on the measurement of the agent who wrote it.** A per-slot
cost ladder returned `7.21 ms fixed + 2.00 ms per slot` — clean, quotable and decision-shaped — and
was checked only because it looked right. It was confounded: a fourth slot reading *cheaper* than a
third, because the four media had been placed close enough together to merge into one volume, so
"another medium" and "another medium in a region already being marched" were the same arm. Four of
the five family-C instances here were caught because something downstream objected — a compiler, a
probe's own control, a blown-out render, a person parsing instead of matching. **That one was caught
prospectively, by distrusting an expected number**, which is the only defence available when nothing
downstream is positioned to disagree.

**And one positive check is worth naming, because it is the inverse of everything above.** Most of
these entries are numbers that looked right and were not. The opposite move is to find a number that
must be **identical** and use identity as the signal: after a change that should have added
assertions to existing cases rather than adding cases, the suite's case count matching the
previously verified total *exactly* confirms the change was what its author thought. **A count that
had moved would have meant something unaccounted for.** Pick a quantity your change must not move,
and check it did not — it is cheaper than checking the quantities it should move, and it fails
loudly when your model of your own edit is wrong.

**One defence in this tree already works, and it is worth copying.** `test_renderer_layout_guards.cpp`
resolves a struct's array extents against constants scraped from named headers, and when it meets a
symbolic name it has not been shown it **fails hard rather than guessing** — its own comment says
why: *"an unresolved extent would give a plausible wrong answer."* On 2026-09-20 that refusal paid
out on a change made long after it was written: a new `media[kMaxMedia * kMediumLanes]` array named
two constants the guard did not have, and it stopped. Writing a literal `64` in the test instead
would have passed every check while the C++ and the WGSL drifted apart the next time a lane was
added. **A check that refuses to proceed on an input it cannot resolve is worth more than one that
resolves it optimistically**, and it is the only entry in this family that is a defence rather than
a wound.

35. **A position probe cannot see a rotation on a rig that is not a hierarchy.** Phase B §51 asked
    whether secondary motion is bounded, so it measured how far `head.x` moved over six minutes of
    timeline and read **exactly 0.00000 m**. The layer was working: measured as a *rotation* it runs
    at 1.4993 degrees against its authored 1.5. `alien-scout.glb` is flat (ADR-553) -- every joint
    is a sibling under `rig` -- so rotating `spine_02.x` does not move `head.x`, and rotating
    `head.x` about its own origin does not move `head.x` either. There was no path from the effect
    to the probe.

    Family C, and the **second** confident zero this flat rig produced in one phase: §45 read three
    of four limb segments as 0.0% deviation, which was true and meant something quite different
    from what it looked like. The general form is that **a probe encodes an assumption about how
    the effect propagates**, and on an ancestor chain "rotation moves descendants" is so reliably
    true that nobody states it. State it, or measure the quantity the mechanism actually writes --
    this layer writes rotations, so the probe should have read rotations from the start.
- **A panel that renders wrong numbers correctly is not debuggable, it is convincing.** Phase B §50
  gathers every quantity its overlays and read-outs display in `Composition::motionDebug`, where it
  is asserted without a GPU and without a panel, and the UI is a thin reader of it. The numbers are
  the part that can be wrong; a diagnostic that is pleasant to look at and wrong is worse than no
  diagnostic, because it ends the investigation. The corollary for anyone reading a debug overlay:
  ask which of the displayed quantities has a test, and treat the rest as a rumour.
- **This rig produces convincing zeros.** `alien-scout.glb` returned `0.0%` for three of four limb
  segments in §45 and `0.00000 m` for secondary motion in §51, and both were true readings of the
  wrong quantity (see 26). **Treat any exact zero from a flat rig as suspect until you know which
  mechanism produced it.**
- **When a filter, census or probe returns the number you expected, that is when to check it. A
  surprising number gets checked for free.**
- **An aggregate cannot separate the two things it sums.** Two instances of the same failure were
  found in one night, in two different aggregations: a grain figure that fell 15% across a ladder
  that added nothing but density, because the tone curve compresses near white; and a whole-frame
  mean luminance that read 49 against 84 for two fog banks of identical optical depth, because the
  larger one **covered more of the frame**. Neither number was wrong; both answered a question about
  the frame when the question was about the medium. **Window the measurement onto the thing that
  changed, or look at the picture.** That is the whole family in one sentence, and it would
  have caught all three of the scans below.
- **Check what your scan matched, not just how many.** 13, 14 and 15 were each caught by looking at
  the matched items — eight files that were the wrong eight, 392 cases where 391 was wanted, eight
  `pgrep` hits that were all shells. Every one announced itself in output somebody nearly skipped.
- **Name every mechanism that could mask the fault before you trust a teeth-check** (16), and
  **suspect the sample domain before the knob when a reachability probe reports zero** (17).


36. **A search truncated by `head` is a search you have not done, and its silence is indistinguishable
   from an answer.**

   Before writing a BVH importer for §20 I checked whether one existed:
   `grep -rli "bvh" src/ tools/ ... | head`. Ten lines came back, every one of them a *bounding
   volume hierarchy* in the path tracer, and I concluded there was no Biovision reader.
   `src/assets/bvh_loader.{hpp,cpp}` — written for 100STYLE specifically, with the scale option and
   the rotation-order survey already in it — sat below the cut.

   **The pipe reported success and the truncation left no trace in the output.** A `grep` that finds
   nothing prints nothing; a `grep` piped into `head` that finds sixty things also prints ten, and
   the two look identical if you only read what came back. The habit that catches it is the one
   entries 13, 14 and 15 converge on: **read what the scan matched, not just how many lines
   arrived** — and count the matches separately (`grep -c`) before capping the display.

   The general form: **a filter you added for readability is still a filter.** `head`, `-m`, a
   `LIMIT`, a default page size and a truncated log all silently narrow a result set, and none of
   them marks the output as partial.

37. **An instrument can become degenerate as the corpus grows, silently, with nobody touching it.**

   §30's contact experiment perturbs a query built from a database sample's own feature vector by a
   fixed +0.05 per dimension and asks which sample the matcher picks. On 1,738 Glowmere samples that
   nudge leaves the choice genuinely open and the experiment works. Re-run unchanged on **420,432**
   samples, the search returned **the seed sample on 600 of 600 steps**: at that density a vector
   displaced by a fixed small amount still identifies its own source uniquely, so **no feature could
   have changed the answer** and the number being compared was the corpus's clip layout rather than
   the matcher's choices.

   **The tell was three identical columns.** Both arms agreed to four decimals on the mean, on the
   worst case, *and on the switch count*. Two arms agreeing on a mean is a null result; two arms
   agreeing on an integer count of events is two arms that made identical decisions, which is a
   statement about the instrument and not about the feature.

   **The fix is not a bigger constant.** A perturbation of 0.5 would work here and fail again at
   four million samples. What works at any size is a perturbation in **the matcher's own units** --
   the derived duplicate radius, the distance at which the search stops being able to tell two
   samples apart -- so the query is ambiguous by construction whatever the density. Here that was
   5.8x the fixed value, and seed-return fell from 600/600 to 194/600.

   The general form, and it is the uncomfortable one: **an experiment that passed its own controls
   at one scale can quietly stop measuring anything at another, and nothing fails.** The test still
   runs, still asserts, still prints a number with four decimals. Ask what the metric can see
   before asking what the feature carries -- the same instinct as 13, 17 and 33, arriving through
   the corpus rather than through the fixture.

38. **Finding a fact in one place tells you nothing about how many places it is in. Grep for the
   second copy of anything found once.**

   `LocomotionState::grounded` carried a comment saying it was "written by neither and read by
   nobody". The write half had been fixed; the comment had not. That was found, and fixed, and the
   class was believed closed — **and it was still there, because `EntityWorld::seek` and
   `EntityWorld::update` publish the locomotion seam in two separate blocks and both carry the
   identical sentence.** Fixing one left the other, and the grep that would have said so takes five
   seconds:

   ```
   grep -n "written by neither" src/entity/entity.cpp   # two hits, not one
   ```

   **A duplicated block duplicates its comments, its constants and its bugs.** Any fact that lives
   inside a copied region lives in N copies, and the first one you find is evidence of N ≥ 1 and
   nothing more. This is the reason a fix can be correct, tested, and still leave the defect in the
   tree.

   The habit: **after finding something by reading, search for its own text before believing you
   have all of it.** Quote a distinctive fragment of the thing itself — the comment sentence, the
   magic number, the expression — rather than the symbol name, because the symbol is what differs
   between copies and the body is what does not.

   It generalises past comments. Two `switch` statements over the same enum, two publication paths
   for one seam, two arms of a test fixture, `seek` and `update`, a JSON reader and a JSON writer:
   each is a place where a fact was copied and can rot independently. Entry 22's dispatch and
   entry 23's two kinds are the same family seen from the code side; this is the same family seen
   from the *fix* side, and it is the one that bites after you think you are done.

39. **Two locally correct decisions can compose into data loss, and no test of either one can see
   it.**

   `PoseLayer::weight` was parsed and never serialised. Read each half on its own and both are
   right, with reasons:

   - the **parser** keeps an authored weight only for `Manual` layers, *because a driven layer's
     weight is written every frame from the seam and an authored one would be overwritten before
     it was read*;
   - the **writer** treats weight as per-frame state and does not save it, which is correct for
     every drive **except** the one case the parser singles out.

   Neither is a mistake. The defect lives in the space between them, and it is not visible from
   either side: a parser test passes, a writer test passes, and loading and saving the shipping
   scene turns fifteen layers off on five characters — **the file still loads cleanly**, and the
   layers report `LayerResolution::Inactive`, which nothing distinguishes from any other reason a
   layer did nothing. A defect hiding behind a second defect.

   **The general form: a round trip is a contract between two functions, and neither function owns
   it.** Every asymmetric pair is a candidate — parser and writer, `seek` and `update`, encode and
   decode, `toJson` and `fromJson`, push and pop. Unit-testing each half is exactly the test that
   cannot find this.

   The cheap check is to **enumerate the keys one side knows and diff them against the other**, not
   to reason about either: here, everything in the `kLayerKeys` whitelist should appear in the
   writer, and `weight` did not. **A key on a read-whitelist is a promise the writer has to keep**,
   because the whitelist exists to warn an author about ignored keys — and a key the writer drops
   is ignored silently, on the way out, where no warning fires.

   Distinct from 22 and 23, which are about two code paths that *do* the same thing diverging.
   This is about two paths that do *opposite* things failing to be inverses.

40. **A test can go green because its subject stopped existing. Absence and compliance are
   indistinguishable to most assertions.**

   `test_abduction_poc` asserts that wandering animals do not walk into things. It loads
   `glowmere-valley-2.scene.json`, which carries **forty `"generator": "mushroom"` sources**, and
   its own comments call the obstacle field load-bearing: *"without the obstacle field the 'not
   inside a tree' assertion below would be asking a question..."*

   `scene::generatorRegistry()` is a process-global `static` map. **Exactly one thing fills it** --
   `Engine`'s constructor, via `registerMushroomGenerator()` and `registerTreeGenerator()` -- and
   `scene::clearGenerators()` empties it. Two tests call that, **one of them from a destructor**,
   so it hands the rest of the process an empty registry by design. The test constructs no
   `Engine`, so it inherited whatever the process happened to hold.

   Run alone, the registry was empty, **forty sources produced no geometry at all**, and the
   obstacle field was missing forty obstacles. **The test passed.** Run after anything that built
   an `Engine`, the mushrooms existed, the routes had to bend around them, and it failed.

   > **A green run meant there were fewer obstacles, not that the animals avoided them.**

   That is the whole entry. Every other failure in this document announces itself as a wrong
   number; **this one announces itself as success**, and nothing about a pass invites anyone to
   look. It is strictly worse than a flaky test: a flaky test is annoying and visible, and this was
   quiet and reassuring.

   **The general form.** An assertion of the shape *"X never does the bad thing"* is satisfied
   both by X behaving and by **there being no opportunity** -- no obstacles, no neighbours, no
   candidates, no content. Any global that a *different* test empties can remove the opportunity.
   So:

   - **A test that depends on a process-global must populate it or assert it, never inherit it.**
     The fix here was not to make the test build an `Engine` so the registry happened to be full;
     it was to register what the scene needs and `REQUIRE(hasGenerator("mushroom"))`. A test that
     relies on someone else having filled a global will lie again the next time the order changes.
   - **Assert the size of the haystack, not only the absence of the needle.** "No animal was inside
     a tree" is worth little without "there were N trees". Any test whose subject is *avoidance*,
     *collision*, *selection* or *filtering* should assert the population it was choosing from.
   - **A global cleared by a destructor is a global with a hostile owner.** Clearing on the way
     *out* of a fixture is correct isolation for that fixture and a landmine for everything after.

   The tell, when it happens: **the test passes alone and fails in company, and the failing run is
   the honest one.** The instinct is to trust the isolated run; here isolation was the broken
   configuration. Found by an order bisect after the obvious explanation -- RNG seeding -- was
   checked and *failed to explain anything*, which is what made it worth bisecting at all.

41. **Every arm started from a fresh load, so a reset that forgot a field could not be seen.**

   `test_glowmere_scrub.cpp` compared a scrub with a play at 30, 45 and 90 s, and each scrub was a
   brand-new `Film` -- loaded, seeked once, compared. All green, 0.000000 m. **The editor never
   does that.** It loads, plays, and then scrubs, so every replay from zero starts from
   `EntityWorld::reset` on a world that has already run -- and `reset` is hand-written, field by
   field, in thirteen behaviours and the world. ADR-700's digest test restored into a world that
   had been somewhere else first and found two things a fresh load hides: `Selector::reset` forgot
   `commitment_`, and `Decide`'s variety window was a `span` over a vector the same step could
   reallocate -- after an earlier run `clear()` had kept the capacity, so no reallocation and a
   different score (0.44 against 0.74), and the aliens 28 m apart at 90 s.

   **The general form: a test of "the same input gives the same output" must vary what came
   before, not only the input.** A fresh fixture is the one history in which every forgotten reset
   is invisible. The habit: when a function's contract is "puts it back", test it on something
   that has been used -- run the subject somewhere else first (past the target, through ordinary
   frames), then ask. And a `span` or a pointer into a container that the same function can grow is
   entry 38's family seen from memory: re-point it after every write, as `dctx.visited` already
   was two lines above the one that was not.

42. **A byte comparison compared bytes nobody wrote, so the verdict depended on what ran before.**

   The triggered-bolt play = scrub proof (`test_bolt_path.cpp`) `memcmp`s two frames' ribbon
   strips. On CI it failed in 3 of 4 runs and passed alone, even with the failing seed: entry 40's
   tell. **But nothing global had leaked.** The two engines computed the same frame, and the strips
   differed only in the three padding bytes of `RibbonStrip {u32, u32, u8}`, which nothing writes.

   Where those bytes come from depends on the compiler:
   - **CI's** (Xcode 26.6) stores the fields straight into the vector, so the padding keeps the
     reused heap block's old data. After one particular case had freed a block holding a float
     (`00 00 3f`), the two engines disagreed.
   - **The local one** (Xcode 27) copies the strip out of a stack slot it only half wrote. The
     residue there was the same frame's floats, equal in both engines. **So the local binary could
     not fail in any order,** and bisecting on it would have bisected nothing.

   Two habits, from ADR-940:
   - **A struct compared byte for byte must have no padding.** Name the bytes, zero them, and
     `static_assert(std::has_unique_object_representations_v<T>)`; floats defeat that trait, so
     `clang -Wpadded` is the census for float structs.
   - **When a case fails only in CI's company, replay CI's own binary in CI's order** before
     bisecting anything local. The run's `bin-release` artifact is kept for a day.
     - Catch2's random order is a per-case hash salted by the seed, so `--rng-seed` plus a subset
       keeps CI's relative order, and `--list-tests` proves it.
     - The binary bakes the runner's checkout path. Rewrite it to a same-length relative path, re-sign
       ad hoc, and run from a `git archive` of the commit.

   **A failure that depends on heap history may not replay on another machine at all.** The 876a11e2
   failure was a two-case pair here, 5 of 5; the 983221a9 one, 924 cases deep, passed here even
   run as CI's exact command. There, the elimination (which bytes *could* differ) is the evidence,
   not a replay.

   ADR-941 is the same lesson from the other side. A test helper returned a record pointing into its
   own dead frame, and **Release passed on whatever the frame still held.** Only UBSan's bool check
   noticed, and only because the byte happened to be 240.

43. **A moderate test signal hid a saturated one, and downstream tuning hid it again.** For two and
   a half weeks `response.bass`, `level`, `levelSlow` and `intensity` read 1 on 80-98% of the frames of every
   commercial track (ADR-1510). ADR-1062's fixed window ended at -12 dBFS; mastered music sits between
   -15 and -4. The response tests passed, because their fixture was a synthetic drum kit at a moderate
   level, which sits inside the window. And nothing downstream disagreed, because about forty scenes were
   tuned by eye against the pinned values: a route depth that only works against 1.0 looks like a good
   route depth. Two habits:
   - **A level-dependent signal is tested on a signal shaped like the real input**, loud-mastered (about
     -8 dBFS RMS, limited) with a breakdown and a drop, and again 24 dB down
     (`tests/support/mastered_song.hpp`, `tests/unit/test_response_range.cpp`). Assert the
     *distribution* (p10, p90, the share near the top, quiet sections against loud ones), not a mean.
   - **Before handing back audio-reactivity work, run `python3 tools/check_response_range.py`** (and
     `--gain -24`). It traces the three real test tracks and exits 1 when a response level misses its
     range target. It skips cleanly where the tracks are absent, so it is a local check, not CI's.
44. **A hold was spent on a gate that could not pass, and the log had no durations to say what else the hold
   cost.** In the gate logs, at least three whole holds of the lock (47 to 59 minutes of CPU suite each, after queue
   waits of 3 to 13 hours) ran on a tree whose assets were not linked: 238, 286 and 247 cases skipped, 24 and 27
   failed. Others ran a binary that was not the head the gate meant to test. None of that needs the GPU or a ticket
   to find out. And no full gate log had a per-case duration, so "which cases make the hold long" could only be
   guessed from gaps between log lines (ADR-2390).
   - **Run `tools/gate/preflight.sh --tree <worktree>` BEFORE taking a ticket** (about 15 to 45 s, no GPU, no lock).
     It refuses unless the tracked files are clean, the binary's revision is HEAD (and was built clean), `ninja`
     has nothing left to build, every asset in `tools/ci/test-assets.list` is present with no dangling link, and
     about a hundred cheap cases pass. It prints `PREFLIGHT OK` or one line per failed check, and exits 3.
   - **Run every suite through `tools/gate/run-binary.sh LOG BINARY [args]`**, or pass `-d yes` yourself. The log
     then ends with the binary's own `BINARY_EXIT=<n>` and Catch2's duration list, and
     `tools/gate/slowest.py LOG -n 20` prints the slowest entries. (`tools/ci/catch2_run.py` already passed it.)
   - The preflight cannot predict the skip count from `--list-tests`: a skip is a runtime decision. It checks the
     inputs the skips come from instead. After the suite, the skip count is still the check (29, plus the one
     expected failure at `test_character_lab_slopes.cpp:187`).
45. **Four shards under a long output path failed 35 cases and segfaulted one, and the cause was the path.**
   2026-12-06: the unlocked CPU suite, sharded with each shard's TMPDIR under a deep review folder, failed every case that
   spawns a fake `claude` and crashed once; the same cases passed alone, with the probe preloaded under a short TMPDIR,
   and in 4 shards under `/tmp/avts.X/N/`. The control-plane attach socket lives under TMPDIR and `sun_path` is 104
   bytes. `tools/gate/cpu-suite.sh unlocked` makes the shard directories itself, short, and `catch2_run.py` warns above
   48 characters (`--tmp-base`). A gate that points shards at a long path gets a wall of unrelated-looking failures.

## Running a gate (ADR-2390)

```sh
tools/gate/preflight.sh --tree "$H" --expect-head "$SHA" || exit 3     # before any ticket: ~15-45 s, no GPU
tools/gate/cpu-suite.sh unlocked "$H/build/release/tests/avgen_tests" "$R/cpu" 4   # no ticket: 4 niced shards
tools/gpu-lock.sh bash hold.sh   # inside: cpu-suite.sh locked ...; tools/gate/gpu-suite.sh ...; mainref.py compare ...
```

- Every suite goes through `tools/gate/run-binary.sh` (or `catch2_run.py`), so the log has `-d yes` durations; list the
  slowest with `tools/gate/slowest.py LOG -n 20`.
- The expected CPU verdict: 5,261 untagged + 74 `[needs-lock]` = the whole default set; skips across both parts add up to
  the single-process count (29 on a machine with the assets) and one expected failure.
- **The main reference record** (`tools/gate/mainref.py`) replaces re-testing main. One record per (full main commit,
  build config) lives in `~/Library/Caches/avgen-ref/<commit>/<config>/record.json` (`AVGEN_REF_CACHE` overrides; it is
  refused inside any git checkout). It holds main's known failing case names and, per standard render
  (`tools/gate/ref-renders.json`: liminal, cel, arl 10:12, nd-08, nd-25, nd-45 at 960x540, 30 fps, PNG), the md5 of every
  frame; frames and assets are never stored. `mainref.py ensure --tree MAIN --parts 'renders;gpu;cpu'` takes what is
  missing, inside a hold, the first time a gate needs it (a render is taken twice and recorded only if byte-stable);
  `compare --tree MAIN --head HEAD --renders liminal,cel,arl` renders only the head and prints IDENTICAL/DIFFERENT;
  `failures --suite gpu --result OUT/result.json` lists new failures against the record.
- **To invalidate it:** `mainref.py invalidate --commit SHA` (or `--tree MAIN`, `--older-than DAYS`, `--all`), or
  `rm -rf ~/Library/Caches/avgen-ref`; `ensure --refresh` retakes a part. The key already changes with the commit, the
  build type, the compiler, every `AVGEN_*` cache switch, the macOS release, the CPU/GPU model and the render definitions.
  Invalidate by hand after a driver or OS update inside one macOS release, or when a standard render's project file
  changes on main without changing the definition.

## End to end (`tools/ci/e2e.py`)

`python3 tools/ci/e2e.py [--bin build/release] [--out dir]` drives the real application, each run under
`tools/gpu-lock.sh`. It needs the Mac's GPU and a window, so it is not a hosted-CI job; run it before a merge that
touches the app, the project load, MIDI or the renderer's lifecycle. About a minute.

- **live:** the editor plays a deterministic 120 BPM track (`tools/make_test_audio.py`), the `midi` ui-script arm
  creates two CoreMIDI virtual sources and plays a scripted performance through Learn into mappings, and
  `--open-sequence` switches Hyperspace and Glitch Signal four times (both procedural: no private asset). Judged on:
  exit 0, `GPU errors: 0`, no `[error]` line, no "unknown targets" (a switch binding the last project's timeline),
  every switch done, resident memory after the last switch within 25% of after the second, the MIDI mappings
  installed, an orderly shutdown, and a non-black capture.
- **headless:** an offline render of 60 frames from 4 s (a seek) to PNGs: exit 0, 60 frames, `GPU errors: 0`, a
  non-black last frame, an orderly shutdown.

**Not covered:** a physical MIDI device (the sources are virtual), a physical audio input (the track plays from a
file), window resizing, device loss, and whether any picture is right (non-black is not correct). Its first run found
the stale-timeline warning on a project switch (fixed in the same pass).

## Studio E2E (`tools/studio-e2e/run.sh`)

Scripted input that uses AV Gen Studio as a person does and checks what each interaction actually did (ADR-2690..2694).
It needs the Mac's GPU and a window, so it is not a hosted-CI job. The script takes the GPU lock itself, once, for the
whole run.

```sh
tools/studio-e2e/run.sh                  # the full suite
tools/studio-e2e/run.sh smoke            # the smoke tests
tools/studio-e2e/run.sh dialogs          # one category; or a comma list of categories, test ids and tags
tools/studio-e2e/run.sh regress          # the owner's hand-found defects
tools/studio-e2e/run.sh visual           # screenshots against the local baselines
tools/studio-e2e/run.sh visual --accept  # take this run's screenshots as the baselines (never automatic)
tools/studio-e2e/run.sh list             # every test, its category and tags
```

Categories: startup, nav, menus, dialogs, overlays, dropdowns, inputs, layout, project, scene, assets, render, edge,
regress, inventory. Tags: smoke, home, regress, visual, edge, last.

- **Read `report.md`** in the output folder (default `build/release/studio-e2e/<timestamp>/`). It opens with the
  totals, then every failure: screen, component, expected, actual, the failed step, the reproduction steps, a
  `FAIL-<id>.png` and the warn/error log lines. Then every test with its steps, the screens covered, and the timed
  interactions (an OUTLIER is over its budget). `inventory/*.tsv` lists every labelled control on each screen.
- **Exit 0 means nothing failed.** A test marked `knownDefect("<branch>")` (a fix in flight elsewhere) reports
  EXPECTED FAIL and does not fail the run. When it starts passing it reports UNEXPECTED PASS, which does fail the
  run: take the mark off.
- **Isolation.** Each Studio gets a scratch HOME, `AVGEN_PREFS_DIR`, TMPDIR and projects under the output folder, the
  fake `claude` (`--ai-script tests/data/studio/e2e.ai-script.json`), and the OS dialogs answered by the test. The
  physical mouse and keyboard are ignored while it runs. It never presses Go Live or opens an output.
  It opens none of this Mac's MIDI ports and no OSC listener, so a controller somebody is playing is not heard;
  tests inject their MIDI.
- **Two processes.** One starts at Home (tests tagged `home`). One opens a disposable copy of the Audio Response Lab
  example, plus a CC0 model in its `assets/`.
- **Writing a test** (`src/app/e2e/tests_*.cpp`). Find controls by window and words (`in(kNewProject, "Create")`),
  never coordinates. Act with `click`, `type`, `key`, `drag`. Then check state: the store, `callTool(...)`, files.
  Every click checks that the pointer really hovers its target. A test must end with nothing open. A defect found by
  hand gets a `regress` test in the change that fixes it.
- **Driving one by hand:** `avgen --e2e <filter> --e2e-out DIR [--project P]`, inside `tools/gpu-lock.sh`, with a
  scratch `HOME` and `AVGEN_PREFS_DIR`. `run.sh` does all of that.
- **Not covered:** the OS file panels themselves (their answer is scripted), real output devices, Claude's real
  account, multi-monitor, drag-and-drop from Finder.

## The scratchpad is shared by every agent in a session

**"Session-specific" does not mean "yours alone."** Every agent spawned by a session inherits the
same scratchpad path, so two agents that both write `suite.log` are writing the same inode. Observed:
two `avgen_tests` PIDs holding one file open for write, two Catch2 summaries interleaved into it, and
a third file containing **zero lines from the agent that created it** — one clean summary, start to
finish, from a different worktree entirely. `/tmp` has the same problem for the same reason.

That last case is why the summary count is not sufficient on its own. Before trusting a suite log:

```sh
grep -c '^test cases:' LOG                        # must be exactly 1
grep -oE 'GitHub/av-gen[a-z0-9-]*/tests' LOG      # must show ONLY your own worktree
echo $?                                            # captured from the binary, not a pipeline
```

The worktree check is the one that catches a log that is entirely somebody else's, because such a
log has exactly one summary and looks perfect. Note that it must tolerate worktrees that no longer
exist: one contaminating process ran in `av-gen-wt-songdirector`, which is not in `git worktree
list` and is not on disk.

**Name scratchpad files by agent or worktree, never by purpose alone.** `suite.log`, `gate.log` and
`build.log` are collision bait; `temporal-suite-<timestamp>-<pid>.log` is not. Build logs collided
far less than suite logs in practice, because a build takes minutes and finishes while several
suites run for an hour and overlap.

A census of one session's scratchpad found **438 `.log` files**, about **120 of them on names two
agents could pick independently** — `suite*` 12, `build*` 14, `gpu*` 16, `base*` 12, `final*` 10.
Roughly **135 were already namespaced** by worktree or pid, so a third of the session had arrived at
this rule unprompted.

**Bumping a numeric suffix makes a collision MORE likely, not less.** `suite.log`, `suite2.log` …
`suite7.log` all existed simultaneously, because re-running and incrementing a digit is what
everybody does — so the next agent that needs a fresh name reaches for the same next digit. A pid or
a timestamp is not a tidier version of `suite2`; it is the only part that makes the name unique.

**Do not clean the directory to fix this.** Some of those files are other agents' live runs, and one
was the evidence that a log had been written by another worktree entirely. Deleting a file somebody
is tailing is a worse failure than clutter.

## Determinism requirements

GPU particle systems use stable stream compaction since 1.0 (ADR-015 revision), so headless
hashes are bit-identical with particles on; the render job's sequence hash is the check.

- `Analyzer`: bit-identical output for identical samples regardless of chunking or run.
- Offline `Engine` runs: bit-identical parameter values and matrices across runs (tested).
- Renderer: identical image hash for identical scene + time on the same GPU (tested). Cross-GPU
  equality is not promised.
- Across commits: `tools/picture_check.py` (ADR-1810) captures three fixed frames of each reference live scene into a
  LOCAL store outside the repository (`~/Library/Application Support/avgen/picture-store`; the frames show commercial
  assets and are never committed) and compares two captures: SAME, WITHIN (at most 0.1% of pixels beyond 2 levels and
  a mean change of at most 0.1 level) or DIFFERS. `capture --label before` on main, `capture --label after` on the
  branch, `compare before after --heatmaps`. A seeded 2% exposure change is DIFFERS on every frame; a clean
  re-capture is SAME (Rift: WITHIN, 1 level).

## Conventions

**Real audio devices (ADR-1550).** Tests that open the machine's real audio devices (the default input, the speakers, BlackHole, private aggregates) skip unless `AVGEN_AUDIO_DEVICE_TESTS=1`. They reconfigure whatever the owner is playing through, so run them deliberately: `AVGEN_AUDIO_DEVICE_TESTS=1 build/release/tests/avgen_tests "[audio],[coreaudio]"`, with nothing playing.

- A bug fix adds a test that failed before the fix.
- Tests that need hardware (audio device, GPU) call `SKIP()` rather than fail when it is absent.
- No test reads a system clock for correctness; timing-based tests (`[device]`) only check
  monotonic progress with generous margins.
- Benchmarks: `Analyzer` hop time and modulation evaluation are reported, not asserted
  (`docs/performance.md`).

## Procedural world suites (2026-09-09)

| Tag | Binary | Covers |
|---|---|---|
| `[spatial]` | unit | attributes, point clouds, operators, fields, effectors |
| `[spline]` | unit | spline kinds, generators, frames, sampling, packing |
| `[grammar]`, `[hierarchy]` | unit | shape grammar operations, recursion, procedural sources |
| `[sdf]` | unit + gpu | node tree evaluation, packed interpreter parity, surface nets, objects |
| `[material]`, `[color]` | unit | material programs, OKLab and palette maths |
| `[graph]` | unit | node registry, typing, evaluation, dirty tracking, subgraphs, library |
| `[fields][gpu]` | gpu | every field kind and falloff, CPU against GPU within 1e-4 |
| `[culling][gpu]`, `[lod]` | gpu + unit | frustum and screen-size culling against a CPU reference, LOD meshes |
| `[debug]` | gpu | debug geometry builder and the drawing pipelines |
| `[states]`, `[assetbrowser]`, `[profile]`, `[library]` | unit | states and macros, asset scanning, profiling, the preset library |
| `[examples]` | gpu | every showcase renders bit-identically twice; the flagship along its arc |

The parity tests are the backbone: any change to a field, effector, SDF node or material op has to
produce the same number on the CPU and the GPU, which is what keeps offline renders honest.

## AI control plane (ADR-094)

| Tag | Binary | Covers |
|---|---|---|
| `[ai][tools]` | unit | the tool registry against a real `app::Engine`: schema validation, structured errors, every tool's behaviour, annotation invariants |
| `[ai][tools][regression]` | unit | the three silent-failure guards — an unbound timeline target, a `Replace` track or route overriding a set, a camera pose written in orbit mode — plus the summary-versus-result check |
| `[ai][provider]` | unit | each vendor adapter against recorded wire payloads, in both directions, with the credential asserted to be in a header and never in the body or the URL |
| `[ai][credentials]` | unit | that a `ProviderConfig` cannot carry a secret, that a file carrying one is refused, and that status text never contains a value |
| `[ai][transaction]` | unit | snapshot round-trips, rebinding after a restore, rollback and commit |
| `[integration][ai]` | unit | the whole path: `submit` → job worker → agent loop → main-thread queue → real tools → real engine, with transactions, rollback, cancellation, budgets and the acceptance scenarios |
| `[integration][ai][threading]` | unit | that tools only ever run on the pumping thread, and that a task the frame loop never services times out rather than deadlocking |

**The only permitted mock is the provider** (spec §52): every tool runs against the real engine, so
a suite that passed against a stand-in would prove only that the stand-in works (§54). Tests use
`ai::MemoryCredentialStore` so nothing ever writes to a developer's real keychain.

The end-to-end path is also runnable outside the test binary:

```
avgen --headless --frames 2 --composition examples/helix/helix.scene.json \
      --ai-script examples/ai/atmosphere.ai.json --save-project /tmp/after.json
```

Everything but the model's judgement is real, so the resulting project and the captured frame can
be diffed against a run without the pass.

## Diagnosing input

`AVGEN_UI_SELFTEST=1 ./build/debug/src/avgen --play` logs two lines every thirty frames: what ImGui
sees of the pointer (position, buttons, the hovered window, whether it captured the mouse) and what
SDL reports (window position, global and window-relative pointer, focus flags, and counts of the
raw mouse events the application received). It separates "the widgets are broken" from "the events
never arrived", which is how the event-queue regression in `OutputManager::pumpEvents` was found.
The counter for filtered events also shows when the application's own window filter is dropping
input meant for the UI.

## Checking the world editor

The editor's *decisions* are ImGui-free and are in `tests/unit/test_world_editor.cpp`: selection,
groups, transforms, duplication, the ghost's placement validity, the gizmo's drag arithmetic,
undo/redo, and the round trip through both a scene file and a project. `edit_history.cpp`,
`world_edit.cpp`, `world_probe.cpp`, `brush.cpp`, `gizmo.cpp` and `world_editor.cpp` are on the unit
test target for exactly that reason (ADR-092).

The editor's *wiring* is not reachable that way, and this project cannot screenshot an ImGui frame.

```sh
./build/release/src/avgen --generate examples/recipes/glowmere-low.recipe.json \
    --ui-script edit --frames 200 --size 1280x800
```

`--ui-script edit` restores the default layout, arms a brush, paints a stroke across the canvas,
undoes it, redoes it, clicks to select, groups two objects and undoes that — all of it through real
SDL events on the process queue, routed by `Window::pumpEvents`, seen by ImGui, gated by the canvas's
hover state. It prints what the scene did on the way out:

```
edit: library has 44 assets; armed 'mushroom_red'; 8 nodes to start
edit: ghost armed=true ... ground=(110.4, -2.5, 93.2) slope 1 deg, 12 instance(s), 12 valid, 0 blocked
edit: first ghost at (111.6, -2.7, 87.9), 0.61 m tall, footprint 0.30 m, ok
edit: painted 24 node(s) in one stroke; undo stack 1 deep, top 'Place 24 x mushroom_red'
edit: after undo, 8 nodes (started at 8)
edit: after redo, 32 nodes
```

**The press has to come before the pointer moves, and that is a property of Dear ImGui rather than
of this arm.** `ImGui_ImplSDL3_UpdateMouseData` replaces the pointer position with the operating
system's cursor at the top of every frame in which the window is focused and no mouse button is
held, so a synthetic motion on its own is overwritten before the frame that would have used it.
While a button is down it leaves the position alone. Any scripted check of the pointer therefore has
to happen mid-drag; the first version of this arm reported "no ground under the cursor" while the
physical mouse sat over a panel, and an earlier one opened an example project because its click
landed in the Assets list of a layout left over from another session.

`AVGEN_EDITOR_TRACE=1` prints the editor's inputs and what it made of them, once per frame: the
mode, whether the pointer is over the canvas, where in normalised device coordinates, whether the
button is down, and whether the ghost is armed and found ground. That is the line that separates
"the brush is broken" from "the pointer never reached the canvas".
