# Command-line tools that link the GPU-free core. They are build targets rather than scripts so a
# world can be inspected with exactly the code the engine samples, not a reimplementation of it.
add_executable(avgen_world_preview world_preview.cpp)
target_link_libraries(avgen_world_preview PRIVATE avgen_core)

# Where the drawn water and the drawn ground disagree with the world (ADR-980): the terrain's chunk
# meshes, every ground level and the water surface, compared on a fine grid with `WorldMap`.
add_executable(avgen_water_probe water_probe.cpp)
target_link_libraries(avgen_water_probe PRIVATE avgen_core)

# The plants a terrain grows in a region, as a scene load places them (GV3 art pass): where a prop or a
# hero can stand without a fern through it, answered without a render.
add_executable(avgen_scatter_probe scatter_probe.cpp)
target_link_libraries(avgen_scatter_probe PRIVATE avgen_core)

# The Help documentation validator (help-system spec 35). A build target rather than a script
# because it reads the same content model the application does: a lint that reimplemented the
# parser would eventually disagree with it, and the disagreement would be silent.
# ADR-2294: the menus and the modified keys are Studio's command table, which is ImGui-free; the lint compiles it in.
add_executable(avgen_help_lint help_lint.cpp
    "${CMAKE_SOURCE_DIR}/src/ui/shell/command_table.cpp" "${CMAKE_SOURCE_DIR}/src/ui/shell/commands.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/shell/workspaces.cpp" "${CMAKE_SOURCE_DIR}/src/ui/editor_layout.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/session/gates.cpp")
target_link_libraries(avgen_help_lint PRIVATE avgen_core)

# What the analysis hears in a track -- tempo, meter estimate, band onsets, per-section profiles --
# and, given a reference grid or kick list, how close it is (ADR-896..899). Links only the core, so it
# measures exactly the analysis the engine runs.
add_executable(avgen_music_report music_report.cpp)
target_link_libraries(avgen_music_report PRIVATE avgen_core)

# The engine's own answers about a song, in the music lab's estimate format (tools/music_lab/FORMAT.md), for the lab's
# scorer to compare with a song's truth. Links only the core and runs exactly the analysis the engine runs.
add_executable(avgen_music_export music_lab/score/export_engine.cpp)
target_link_libraries(avgen_music_export PRIVATE avgen_core)

# A stand-in for a MIDI keyboard and a synth (ADR-1025): a CoreMIDI virtual source plus a small synthesizer played
# into an audio output (BlackHole), for measuring and testing live Sonic input without the owner's hardware.
add_executable(avgen_sonic_probe sonic_live_probe.cpp)
target_link_libraries(avgen_sonic_probe PRIVATE avgen_core miniaudio::miniaudio)


# The engine outside the application (code audit CA-010). `app::Engine` and what it needs live in
# the executable's glob rather than in a library, so a tool that loads a project names them -- and the
# three hand-copied lists this replaces had already drifted. One list of the app/ sources, and the
# ui/ files `edit_system.cpp` and `ai_edit_sink.cpp` reach into (the undo stack), named here so a
# tool that does not link `avgen_platform` stays free of Dear ImGui and a window. `frame_range.cpp`
# goes with `render_settings.cpp` (ADR-383), as it does in `avgen_render_tests`.
set(AVGEN_TOOL_ENGINE_APP_SOURCES
    "${CMAKE_SOURCE_DIR}/src/app/engine.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/contact_scan.cpp" # ADR-3233: the engine keeps the latest scan
    "${CMAKE_SOURCE_DIR}/src/app/engine_project.cpp" # QA pass 2: engine.cpp's project persistence
    "${CMAKE_SOURCE_DIR}/src/app/engine_save_as.cpp" # ADR-3278: Save As
    "${CMAKE_SOURCE_DIR}/src/app/offline_worker.cpp" # ADR-3356: engine.cpp owns one
    "${CMAKE_SOURCE_DIR}/src/app/autosave.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/engine_shader_block.cpp" # ADR-3186: the shader layers as a project block
    "${CMAKE_SOURCE_DIR}/src/app/look_pickers.cpp" # ADR-3392: the look pickers
    "${CMAKE_SOURCE_DIR}/src/app/engine_text_block.cpp" # ADR-3393: words over the picture
    "${CMAKE_SOURCE_DIR}/src/app/interactive_resolution.cpp" # ADR-1100: the engine's live block
    "${CMAKE_SOURCE_DIR}/src/app/transport.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/settings.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/project_cleanup.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/claude_accounts.cpp" # ADR-2298: settings.cpp reads its section
    "${CMAKE_SOURCE_DIR}/src/app/gemini_account.cpp" # ADR-3400: likewise
    "${CMAKE_SOURCE_DIR}/src/app/recent_files.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/render_settings.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/frame_range.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/control_hub.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/take_recorder.cpp" # control_hub.cpp records takes through it
    "${CMAKE_SOURCE_DIR}/src/app/scene_states.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/world_director.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/music_runtime.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/placement.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/edit_system.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/camera_director.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/profile_capture.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/job_system.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/world_builder.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/ai_edit_sink.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/edit_capture.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/viewport_camera.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/examples.cpp")
set(AVGEN_TOOL_ENGINE_UI_SOURCES
    "${CMAKE_SOURCE_DIR}/src/ui/edit_history.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/world_edit.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/world_editor.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/world_probe.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/brush.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/gizmo.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/edit/gizmo_session.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/kit/property_row_logic.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/session/gates.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/session/availability.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/session/gesture_transaction.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/session/session_client.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/session/tool_ids_gen.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/output_preview.cpp")

# Compiled once for every tool here that links `avgen_core` alone, instead of once per tool.
add_library(avgen_tool_engine OBJECT ${AVGEN_TOOL_ENGINE_APP_SOURCES} ${AVGEN_TOOL_ENGINE_UI_SOURCES})
target_link_libraries(avgen_tool_engine PUBLIC avgen_core)

# The viewport overlay, rasterised into a PNG with no window and no GPU (ADR-194).
#
# This repository states in two places that it cannot screenshot an ImGui frame, and the world
# editor is built around that -- every decision it makes is ImGui-free so it can be asserted rather
# than looked at. That is right for the decisions and useless for the drawing: "is the label on the
# character or off the side of the canvas" and "is a grid cell at alpha 46 visible at all" are not
# assertions. This runs the real `drawViewportOverlay` against a real scene and rasterises the draw
# list in software, so what comes out is the overlay itself and not a second implementation of it.
#
# It needs avgen_platform for the overlay and Dear ImGui, and the app/ sources for app::Engine (see
# AVGEN_TOOL_ENGINE_APP_SOURCES above). No device is touched at runtime.
if(TARGET avgen_platform)
    # The app/ list, not `avgen_tool_engine`: `avgen_platform` already carries the ui/ files.
    add_executable(avgen_overlay_shot overlay_shot.cpp ${AVGEN_TOOL_ENGINE_APP_SOURCES}
        "${CMAKE_SOURCE_DIR}/src/app/output_manager.cpp")
    target_link_libraries(avgen_overlay_shot PRIVATE avgen_platform)
    avgen_set_warnings(avgen_overlay_shot)
endif()

# The farm-animal placer (ADR-209, Part 1). A build target rather than a script for the reason the
# Tree of Life emitter gives: it asks the engine's own questions of the world -- walkable, wet,
# steep, under canopy, inside a recorded solid -- against the real WorldMap, the real ecology
# scatter and the real per-instance obstacle field the scene builds at load. A Python placer would
# hold a second copy of the terrain noise and the two would drift apart silently.
add_executable(avgen_place_farm_animals place_farm_animals.cpp)
target_link_libraries(avgen_place_farm_animals PRIVATE avgen_core)

# The atmospheric preset dumper (ADR-230, §10). A build target rather than a table in the scene
# emitter for the reason the Tree of Life emitter gives: a Python copy of every tuned radiance would
# drift from applyCometStyle/applyAuroraStyle silently, and the first symptom would be a shipped
# example that no longer matches the preset the UI offers under the same name.
add_executable(avgen_atmos_presets atmos_presets.cpp)
target_link_libraries(avgen_atmos_presets PRIVATE avgen_core)

# ADR-3385: what the automatic project clean-up would do to a project. It only reads.
add_executable(avgen_cleanup_plan cleanup_plan.cpp "${CMAKE_SOURCE_DIR}/src/app/project_cleanup.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/project_cleanup_scan.cpp" "${CMAKE_SOURCE_DIR}/src/app/workspace_journal.cpp"
    "${CMAKE_SOURCE_DIR}/src/assets/blend_links.cpp" "${CMAKE_SOURCE_DIR}/src/assets/small_copies.cpp" "${CMAKE_SOURCE_DIR}/src/core/hash.cpp"
    "${CMAKE_SOURCE_DIR}/src/core/project_folder.cpp")
target_include_directories(avgen_cleanup_plan PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(avgen_cleanup_plan PRIVATE fmt::fmt nlohmann_json::nlohmann_json tinyexr)

# TEMPORARY (docs/investigations/ui-responsiveness.md). Delete with the file.
add_executable(avgen_bench_flatten bench_flatten.cpp)
target_link_libraries(avgen_bench_flatten PRIVATE avgen_core)

# The Quality Lab (ADR-250): a measurement instrument for the renderer, kept out of the engine.
add_subdirectory(quality-lab)

# TEMPORARY (docs/character-ai-research.md, Phase 0). Delete with the file.
add_executable(avgen_charai_probe charai_probe.cpp)
target_link_libraries(avgen_charai_probe PRIVATE avgen_core)

# The offline motion pipeline (Phase A step 12). A build target rather than a script because it
# uses exactly the importer, analyser, retargeter and pack writer the engine uses: a
# reimplementation would eventually disagree with them, and the disagreement would be silent.
add_executable(avgen_motion motion_build.cpp)
target_link_libraries(avgen_motion PRIVATE avgen_core)

# PROOF (character animation research): the engine's joint positions for a clip, to compare with Blender's.
add_executable(avgen_clip_joints clip_joints.cpp)
target_link_libraries(avgen_clip_joints PRIVATE avgen_core)

# TEMPORARY (docs/design/autonomous-character-animation.md, Phase A). The alien-leg IK probe:
# can the analytic solver reach and hold a target on a chain whose joints are not each other's
# ancestors? Delete it with the architecture it informs.
add_executable(avgen_motion_probe motion_probe.cpp)
target_link_libraries(avgen_motion_probe PRIVATE avgen_core)

# TEMPORARY (ADR-273). Delete with the phase it priced.
add_executable(avgen_seek_probe seek_probe.cpp)
target_link_libraries(avgen_seek_probe PRIVATE avgen_core)

# ADR-1725: the Audio Response Lab's causal replay -- a file through the live analysis path (Analyzer, BeatTracker,
# CausalOnsetDetector, the runner's carry) without a device or a thread.
add_executable(avgen_audio_lab_replay audio_lab_replay.cpp)
target_link_libraries(avgen_audio_lab_replay PRIVATE avgen_core)

# TEMPORARY (ADR-383, the audit's W6). The Metal ray-tracing DECISION, not a backend: does Metal
# beat Embree on an M2, where there is no hardware RT unit? Delete it with the decision it informs.
if(APPLE)
    add_executable(avgen_metal_rt_probe metal_rt_probe.mm)
    set_source_files_properties(metal_rt_probe.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(avgen_metal_rt_probe PRIVATE avgen_tool_engine
        "-framework Metal" "-framework Foundation")
endif()


# Phase D §58/§64: simulate a scene headless and print one line per decision any character makes,
# plus the §41 "why" report on request. A permanent tool, not a probe: it is the offline half of
# "why is this character doing that", and its --repeat and --seek modes are the determinism checks.
add_executable(avgen_behavior_trace behavior_trace.cpp)
target_link_libraries(avgen_behavior_trace PRIVATE avgen_core)

# ADR-826 (Glowmere review build, item 9): simulate a scene or a project headless and report each
# character's motion and behaviour quality -- root pops, foot slip, stuck time, activity churn --
# as individual metrics in JSON. It drives the real `app::Engine`, so a project's Director and
# staging move the cast exactly as they do in the film; that is `avgen_tool_engine` (top of this file).
add_executable(avgen_character_quality character_quality.cpp)
target_link_libraries(avgen_character_quality PRIVATE avgen_tool_engine)

# Glowmere Valley 3: where every character is at every moment of a film, so a camera can be placed
# on somebody who is not following a script. Runs the same offline engine as the quality meter.
add_executable(avgen_cast_trace cast_trace.cpp)
target_link_libraries(avgen_cast_trace PRIVATE avgen_tool_engine)

# The GV3 art pass (ADR-982): how far a character's planted feet slide as it sets off from standing,
# read from the drawn pose every frame of the same offline engine.
add_executable(avgen_foot_probe foot_probe.cpp)
target_link_libraries(avgen_foot_probe PRIVATE avgen_tool_engine)

# ADR-923: the Director's Song Mode cut of a project as JSON -- every shot's span, subject, arc and
# the reason for its duration -- on the CPU, for a generator iterating on a plan without the GPU.
add_executable(avgen_song_cut song_cut.cpp)
target_link_libraries(avgen_song_cut PRIVATE avgen_tool_engine)

# Phase D §58: validate a scene's autonomous characters before runtime.
add_executable(avgen_character_validate character_validate.cpp)
target_link_libraries(avgen_character_validate PRIVATE avgen_core)

# ---- sanitizer runtimes ------------------------------------------------------------------------
# Every executable above links `avgen_core`, which is instrumented under `--preset asan` and
# `--preset tsan`. A tool that does not also link the sanitizer runtime fails with undefined
# `___asan_*` symbols -- and because ninja stops at the first failing target and these are ordered
# *before* `avgen_tests`, that broke the whole documented sanitizer workflow: `docs/testing.md`
# tells you to run `cmake --preset asan && cmake --build --preset asan && ctest --preset asan`, and
# the suite binary was never reached. Found by the QA pass of 2026-09-22, which went looking for an
# ownership audit and found it could not build one.
#
# Applied to every target in this directory rather than named one at a time, because the defect was
# exactly that thirteen of fourteen tools had been added without the call and a fourteenth would
# have been added the same way. `avgen_overlay_shot` already gets these through
# `avgen_set_warnings`; repeating a `-fsanitize` flag is idempotent.
get_property(avgen_tool_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(avgen_tool IN LISTS avgen_tool_targets)
    get_target_property(avgen_tool_type ${avgen_tool} TYPE)
    if(avgen_tool_type STREQUAL "EXECUTABLE")
        avgen_set_sanitizers(${avgen_tool})
    endif()
endforeach()
