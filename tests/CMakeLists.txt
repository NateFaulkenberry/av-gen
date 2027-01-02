include(Catch)

file(GLOB_RECURSE AVGEN_UNIT_TEST_SOURCES CONFIGURE_DEPENDS unit/*.cpp integration/*.cpp support/*.cpp)
add_executable(avgen_tests ${AVGEN_UNIT_TEST_SOURCES})
include(StdTypeinfoCheck)
avgen_check_std_typeinfo(avgen_tests)
target_include_directories(avgen_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
# The Quality Lab's metric engine, so its distortion ladder (docs/quality-lab/metrics.md 4.1) runs
# in the ordinary unit suite rather than in a harness of its own.
target_link_libraries(avgen_tests PRIVATE tinyexr::tinyexr PRIVATE avgen_quality_metrics)
# Integration tests drive app::Engine, which lives in the app sources; compile the GPU-free part in.
target_sources(avgen_tests PRIVATE
    "${CMAKE_SOURCE_DIR}/src/app/settings.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/missing_history.cpp" # ADR-3448
    "${CMAKE_SOURCE_DIR}/src/app/claude_accounts.cpp" # ADR-2298: the Claude accounts model (settings.cpp reads it)
    "${CMAKE_SOURCE_DIR}/src/app/gemini_account.cpp" # ADR-3400
    "${CMAKE_SOURCE_DIR}/src/app/engine.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/contact_scan.cpp" # ADR-3233: the engine keeps the latest scan
    "${CMAKE_SOURCE_DIR}/src/app/engine_project.cpp" # QA pass 2: engine.cpp's project persistence
    "${CMAKE_SOURCE_DIR}/src/app/engine_save_as.cpp" # ADR-3278: Save As
    "${CMAKE_SOURCE_DIR}/src/app/autosave.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/autosaver.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/engine_shader_block.cpp" # ADR-3186: the shader layers as a project block
    "${CMAKE_SOURCE_DIR}/src/app/engine_text_block.cpp" # ADR-3393: words over the picture
    # ADR-902: `avgen --audit-routes` -- an offline engine and a report, no GPU, so it is checked here.
    "${CMAKE_SOURCE_DIR}/src/app/route_audit_cli.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/sonic_trace_cli.cpp"
    # ADR-1057: the spatial validator's film pass -- an offline engine and the CPU SDF, no GPU.
    "${CMAKE_SOURCE_DIR}/src/app/film_validate.cpp"
    # ADR-927: `avgen --propose-reactivity` -- the same shape, checked here for the same reason.
    "${CMAKE_SOURCE_DIR}/src/app/reactivity_cli.cpp"
    # The transport (ADR-102): the playback state machine and the frame arithmetic. Deliberately
    # engine-free and clock-free so the state machine can be checked without a device or a window.
    "${CMAKE_SOURCE_DIR}/src/app/transport.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/recent_files.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/render_settings.cpp"
    # ADR-2701: re-runs a sequence render with --resume after a GPU failure; spawns a child, no GPU of its own.
    "${CMAKE_SOURCE_DIR}/src/app/render_supervisor.cpp"
    # The frame-range driver (ADR-383): the range arithmetic, the frame loop, the hash chain and
    # the bounded writer pool, with no GPU and no renderer in any of it. On this list for the
    # reason `output_preview.cpp` is -- a sequence that is a frame short, or hashes out of order,
    # is the kind of wrong that a device is not needed to find and a device makes harder to find.
    "${CMAKE_SOURCE_DIR}/src/app/frame_range.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/offline_worker.cpp"
    # A path-traced sequence (ADR-383). It needs no GPU -- which is the whole point of it -- so it
    # belongs in the CPU suite where it can actually be run.
    "${CMAKE_SOURCE_DIR}/src/app/trace_sequence.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/render_audio.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/contact_sound.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/control_hub.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/take_player.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/offline_engine.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/rehearsal.cpp" # ADR-3360
    "${CMAKE_SOURCE_DIR}/src/app/rehearsal_sound.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/rehearsal_reach.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/take_recorder.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/take_control.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/take_playback.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/take_render.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/scene_states.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/profile_capture.cpp"
    # The adaptive render-scale controller (§15-§17). Deliberately GPU-free and clock-free -- it
    # takes a GPU time and a wall time per frame and returns a rung -- so the control law can be
    # checked for the thing a benchmark cannot show it: that it settles instead of oscillating.
    "${CMAKE_SOURCE_DIR}/src/app/interactive_resolution.cpp"
    # ADR-2134: the cloud march's knobs under the live ladder's levers -- arithmetic on the clouds block, no device.
    "${CMAKE_SOURCE_DIR}/src/rendering/cloud_march_quality.cpp"
    "${CMAKE_SOURCE_DIR}/src/rendering/volumetric_light_medium.cpp" # ADR-2210: the GPU-free half
    # ADR-1090: the live profiler's logic (statistics, categories, candidates, writers). No device.
    "${CMAKE_SOURCE_DIR}/src/app/live_drop_reason.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/live_profile.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/live_profile_hook.cpp"
    # ADR-1108..1113: the Phase 5 optimizer's logic (contribution, heroes, A/B reading, search). No device.
    "${CMAKE_SOURCE_DIR}/src/app/live_optimize.cpp"
    # The example index is JSON and paths. It is here so the menu the application builds is the one
    # the test reads: checking the raw JSON instead passed on an index the application then refused.
    "${CMAKE_SOURCE_DIR}/src/app/examples.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/world_director.cpp"
    # The job system is threads and state; no device needed (ADR-064).
    "${CMAKE_SOURCE_DIR}/src/app/job_system.cpp"
    # Generate World: composition on a worker, install on the main thread (ADR-066).
    "${CMAKE_SOURCE_DIR}/src/app/world_builder.cpp"
    # Viewport camera gestures are vector arithmetic over an eye and a target (ADR-068).
    "${CMAKE_SOURCE_DIR}/src/app/ai_edit_sink.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/edit_capture.cpp"
    # ADR-763: recording a live performance into a baked one, on scratch copies.
    "${CMAKE_SOURCE_DIR}/src/app/directing_record.cpp"
    # ADR-931: the evaluator hook's host side -- a scratch copy, child processes and the Critic's
    # answer -- checked here with stand-in programs; no GPU and no Critic needed.
    "${CMAKE_SOURCE_DIR}/src/app/directing_evaluate.cpp"
    # ADR-3204: the real music providers (Beat This!, Apple's helper); a test can install them on an offline engine.
    "${CMAKE_SOURCE_DIR}/src/app/song_providers.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/edit_system.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/viewport_camera.cpp"
    # The editor shell's panel registry and layout file (ADR-076). Deliberately ImGui-free so it
    # can be checked here; the dock builder that reads it lives in avgen_platform.
    "${CMAKE_SOURCE_DIR}/src/ui/editor_layout.cpp"
    # The output preview's arithmetic (ADR-246). Here for the same reason `editor_layout.cpp` is:
    # the frame's geometry, the zoom, the safe areas and every coordinate conversion a click goes
    # through are ImGui-free, and a viewport rule that needs a window and a device to check is a
    # rule nobody checks. The drawing half lives in control_panel.cpp and is not on this list.
    "${CMAKE_SOURCE_DIR}/src/ui/output_preview.cpp"
    # The Help sidebar's navigation (ADR-361). Same reason again: the sidebar drew every recently
    # viewed topic a second time under its category, with the same id, and Dear ImGui said so at
    # runtime and nowhere else. The grouping is now data, it is ImGui-free, and a test asserts the
    # property that was violated. `help_panel.cpp` -- the drawing half -- is not on this list.
    "${CMAKE_SOURCE_DIR}/src/ui/help_sidebar.cpp"
    # The world editor (ADR-092). Every decision it makes -- what the ghost says, which handle the
    # pointer is over, what a drag means, what undo restores -- is ImGui-free for exactly this
    # reason: an editor whose behaviour can only be checked by looking at it is an editor nobody
    # checks. The drawing half (viewport_overlay.cpp, world_edit_panel.cpp) is not on this list.
    "${CMAKE_SOURCE_DIR}/src/ui/edit_history.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/undo_files.cpp" # ADR-3385
    "${CMAKE_SOURCE_DIR}/src/ui/world_edit.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/world_probe.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/brush.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/gizmo.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/world_editor.cpp"
    # The Effects section's decisions (ADR-702): the Add Effect menu, a card's rows, the status
    # badge, stack moves and the recorded structural edit. Same reason as the line above.
    "${CMAKE_SOURCE_DIR}/src/ui/effects_panel_logic.cpp"
    # The Routes list's path filter, twin, two-click remove and edit recorder (ADR-2980).
    "${CMAKE_SOURCE_DIR}/src/ui/routes_list_logic.cpp"
    # The Director panel's decisions (spec §35, ADR-762): item marks, grouped changes, the buttons.
    "${CMAKE_SOURCE_DIR}/src/ui/director_panel_logic.cpp"
    # ADR-937: the Sequence panel's treatment editor -- which dials a treatment has, which can be
    # edited in place, the edit and "edit a copy". Same reason as the panels above.
    "${CMAKE_SOURCE_DIR}/src/ui/treatment_editor_logic.cpp"
    # ADR-2900: the Sequence panel's track rows and where a drag of them lands.
    "${CMAKE_SOURCE_DIR}/src/ui/timeline_rows.cpp"
    # ADR-3010: the track rows' heights at each density and the clip label ladder.
    "${CMAKE_SOURCE_DIR}/src/ui/timeline_layout.cpp"
    # ADR-520: the particle section's weather rows. Same reason, one panel over -- the table names
    # thirteen parameter paths by string and a wrong one draws an empty box instead of failing.
    "${CMAKE_SOURCE_DIR}/src/ui/particle_weather_rows.cpp"
    # Studio's project experience (ADR-2272..2275): the app states, the project flows, imports and Home's model.
    # ImGui-free, so the CPU suite checks them without a window.
    "${CMAKE_SOURCE_DIR}/src/ui/studio/app_state.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/studio/project_flows.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/studio/export_model.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/studio/project_assets.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/studio/home_files.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/studio/home_model.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/studio/project_controller.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/studio/overview_model.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/warning_words.cpp"
    # The camera director's join: heroes to a brief, a sequence onto the timeline (ADR-075).
    "${CMAKE_SOURCE_DIR}/src/app/camera_director.cpp"
    # Musical events published as signals (ADR-073). engine.cpp holds a MusicRuntime, so this has to
    # be on the list for the test binary to link one -- without it the implementation is forced into
    # the header, which is a build constraint masquerading as a design decision.
    "${CMAKE_SOURCE_DIR}/src/app/music_runtime.cpp"
    # Placement layout is geometry over a click and a surface (ADR-069).
    "${CMAKE_SOURCE_DIR}/src/app/placement.cpp"
    # Output mapping maths/JSON and the output set are GPU-free (milestone 1.2).
    "${CMAKE_SOURCE_DIR}/src/rendering/output_mapping.cpp"
    # Light packing, the froxel grid, the LTC fit and the cascade maths are GPU-free (ADR-033/034).
    "${CMAKE_SOURCE_DIR}/src/rendering/light_data.cpp"
    # The frame timeline's interval arithmetic is GPU-free so it can be pinned without a device.
    "${CMAKE_SOURCE_DIR}/src/gpu/timeline_math.cpp"
    # ADR-3274: how a pass is cut into bands is arithmetic over measured times.
    "${CMAKE_SOURCE_DIR}/src/gpu/slice_plan.cpp"
    # ADR-1811: the persistent pipeline cache's file store is plain files; its damage handling is checked here.
    "${CMAKE_SOURCE_DIR}/src/gpu/blob_cache.cpp"
    # The frame statistics' arithmetic is GPU-free for the same reason (ADR-077): submitted-triangle
    # widening, the per-label medians and the removal attribution are where these can be wrong.
    "${CMAKE_SOURCE_DIR}/src/rendering/render_stats.cpp"
    "${CMAKE_SOURCE_DIR}/src/rendering/shadow_math.cpp"
    # Phase C's two selectors (ADR-122/123). Screen-space importance and the representation choice
    # are pure arithmetic over a scene and a camera -- no device, and deliberately so: the flicker
    # risk lives in the hysteresis and it has to be checkable without rendering anything.
    "${CMAKE_SOURCE_DIR}/src/rendering/importance.cpp"
    "${CMAKE_SOURCE_DIR}/src/rendering/representation.cpp"
    # The culling decision and its reason codes (Visibility / Culling Lab). Same shape and the same
    # reason as the three selectors above: whether an instance is drawn is arithmetic over a camera,
    # a bounding sphere and a set of limits, and the bug that put this file here -- a cull sphere
    # that did not contain the tree it was culling -- is provable from the asset's own bounds with
    # no device in the room. It is also compiled into avgen_gpu, where the renderer calls it.
    "${CMAKE_SOURCE_DIR}/src/rendering/visibility.cpp"
    # Phase D's third selector (ADR-133). Same shape and the same reason: the tier a drawable shades
    # at is pure arithmetic over an importance record and a policy.
    "${CMAKE_SOURCE_DIR}/src/rendering/material_tier.cpp"
    # The selected object's transform history (forensics 4.3/9.3): it reads the renderer's published
    # diagnosis, which is names and numbers, so it belongs where it can be checked without a device.
    "${CMAKE_SOURCE_DIR}/src/rendering/transform_history.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/output_manager.cpp"
    # ADR-1026: the Live panel's projection -- the display choice, the scaling and the state machine.
    "${CMAKE_SOURCE_DIR}/src/app/projection.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/show_opening.cpp"
    # ADR-1063: the live scene switcher's decisions -- the list, stepping, program change, the response carry.
    "${CMAKE_SOURCE_DIR}/src/app/live_scenes.cpp"
    # ADR-2425: the set list -- the performer's own projects, who may cue, cold or warm.
    "${CMAKE_SOURCE_DIR}/src/app/set_list.cpp")
# ADR-2260..2269 (Studio UI overhaul, Phase B): the preferences override, the Session access layer (src/ui/session/,
# every file ImGui-free by rule), the shared store and the shell's registries. Globbed for session/ so a file added
# there is tested without touching this list; the shell's drawing halves (M2) are not on it.
file(GLOB AVGEN_UI_SESSION_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/ui/session/*.cpp")
# 114 D2: the Draft view's ImGui-free half (src/ui/draft/draft_logic.cpp and draft_model.cpp).
file(GLOB AVGEN_UI_DRAFT_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/ui/draft/*_logic.cpp"
     "${CMAKE_SOURCE_DIR}/src/ui/draft/*_model.cpp")
file(GLOB AVGEN_UI_INSPECT_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/ui/inspect/*_logic.cpp"
     "${CMAKE_SOURCE_DIR}/src/ui/inspect/*_model.cpp")
target_sources(avgen_tests PRIVATE
    ${AVGEN_UI_SESSION_SOURCES}
    "${CMAKE_SOURCE_DIR}/src/platform/preferences_path.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/kit/tokens.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/kit/kit_logic.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/kit/text_flow_logic.cpp" # ADR-2665: the selectable text flow's layout
    "${CMAKE_SOURCE_DIR}/src/ui/studio/store.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/studio/write_guard.cpp" # C1: the one-writer guard
    # ADR-2407 (Phase F): the Perform controller, the Go-live gate, the monitor (with the frame graph it shares with the
    # legacy Performance panel) and the performer controls.
    "${CMAKE_SOURCE_DIR}/src/app/live_mode.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/frame_graph.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/studio/go_live_gate.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/studio/live_sweep.cpp" # ADR-2446 (F-11): the live sweep's judgement
    "${CMAKE_SOURCE_DIR}/src/ui/studio/perform_monitor.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/studio/perform_target.cpp" # ADR-3343
    "${CMAKE_SOURCE_DIR}/src/ui/studio/performer_controls.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/studio/perform_rides.cpp" # ADR-2416 (F-3): show rides and the held chord
    "${CMAKE_SOURCE_DIR}/src/ui/studio/set_list_view.cpp" # ADR-2425 (F-6): the set list's rows
    "${CMAKE_SOURCE_DIR}/src/ui/shell/workspaces.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/shell/commands.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/shell/command_table.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/shell/about_text.cpp" # ADR-3415
    "${CMAKE_SOURCE_DIR}/src/ui/shell/whats_new_text.cpp" # ADR-3418
    "${CMAKE_SOURCE_DIR}/src/app/updates/updates.cpp" # ADR-3417
    "${CMAKE_SOURCE_DIR}/src/app/updates/place.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/updates/going_back.cpp" # ADR-3418
    "${CMAKE_SOURCE_DIR}/src/ui/shell/palette_logic.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/shell/status_logic.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/shell/account_menu_logic.cpp" # ADR-2298
    # ADR-2277..2279 (A2): the Create workspace's journal and its ImGui-free model.
    "${CMAKE_SOURCE_DIR}/src/app/workspace_journal.cpp"
    # ADR-3385: the automatic project clean-up.
    "${CMAKE_SOURCE_DIR}/src/app/project_cleanup.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/project_cleanup_scan.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/project_cleanup_run.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/project_cleaner.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/cleanup_host.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/project_users.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/demo_run.cpp" # ADR-2520: the acceptance demos' step bookkeeping
    "${CMAKE_SOURCE_DIR}/src/ui/e2e/e2e_logic.cpp" # ADR-2690: the Studio E2E suite's matching, layout checks, report
    "${CMAKE_SOURCE_DIR}/src/ui/workspace/create_logic.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/claude_notice.cpp" # ADR-3424
    "${CMAKE_SOURCE_DIR}/src/ui/workspace/change_set_logic.cpp"
    # ADR-2360 (C0.3): the Create frame's thread, results and Claude Code seam; the kit's image cache; the usage meter.
    "${CMAKE_SOURCE_DIR}/src/ui/workspace/create_claude.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/workspace/create_thread_logic.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/workspace/create_decision_logic.cpp" # C1: decision cards and the show-hold card
    "${CMAKE_SOURCE_DIR}/src/ui/workspace/create_results_logic.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/workspace/result_links_logic.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/workspace/create_usage_logic.cpp" # ADR-2450: per-agent usage, the weekly share
    # C1: the result viewer's decisions and the review set's planner.
    "${CMAKE_SOURCE_DIR}/src/ui/workspace/result_viewer_logic.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/workspace/review_set_logic.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/workspace/notes_model.cpp" # C1: notes
    "${CMAKE_SOURCE_DIR}/src/ui/workspace/notes_viewer_logic.cpp" # C1: the notes in the result viewer
    "${CMAKE_SOURCE_DIR}/src/ui/workspace/notes_compose_logic.cpp" # ADR-2650: the inline note field
    "${CMAKE_SOURCE_DIR}/src/ui/workspace/drawing_logic.cpp"  # ADR-3271: the pencil's strokes and the marked copy
    "${CMAKE_SOURCE_DIR}/src/ui/workspace/drawing_export.cpp" # ADR-3271: writing the marked picture
    # ADR-2398 (E-11): the Render workspace's form, queue, job rows and output rows.
    "${CMAKE_SOURCE_DIR}/src/ui/workspace/render_logic.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/workspace/show_setup_logic.cpp" # ADR-2426 (F-8): Show setup's decisions
    "${CMAKE_SOURCE_DIR}/src/ui/workspace/takes_logic.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/kit/image_cache.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/kit/clip_pacing.cpp" # ADR-2730: the clip player's clock, read-ahead and frame ring
    "${CMAKE_SOURCE_DIR}/src/ui/shell/usage_meter_logic.cpp"
    # ADR-2364..2369 (D1): Inspect's ImGui-free halves (the one selection's readers, the inspection model).
    ${AVGEN_UI_INSPECT_SOURCES}
    ${AVGEN_UI_DRAFT_SOURCES})
# ADR-2406 (Phase E): the property row's logic and Session halves, and Edit's ImGui-free models (parameter search,
# the history list, the pointer-to-editor table and the Problems merge). Globbed for src/ui/edit/ so a file added there
# is tested without touching this list; the row's drawing half (ui/kit/property_row.cpp) is not on it.
file(GLOB AVGEN_UI_EDIT_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/ui/edit/*.cpp")
target_sources(avgen_tests PRIVATE
    ${AVGEN_UI_EDIT_SOURCES}
    "${CMAKE_SOURCE_DIR}/src/ui/kit/property_row_logic.cpp"
    "${CMAKE_SOURCE_DIR}/src/ui/kit/row_session.cpp")
target_link_libraries(avgen_tests PRIVATE avgen_core Catch2::Catch2WithMain)
# ADR-3088: the archive tests build their zips and gzips in the test with the system zlib (no committed archive blobs).
if(APPLE)
    target_link_libraries(avgen_tests PRIVATE z)
else()
    find_package(ZLIB REQUIRED)
    target_link_libraries(avgen_tests PRIVATE ZLIB::ZLIB)
endif()
avgen_set_warnings(avgen_tests)
# The stem-analysis fixture (stems-multichannel M1): generated into the build tree by tools/make_stem_fixture.py before
# the tests build, so no test depends on audio in the repository and none SKIPs for want of it. Without a Python 3 the
# directory is empty and the stem tests SKIP saying so (tests/support/stem_fixture.hpp).
find_package(Python3 COMPONENTS Interpreter)
set(AVGEN_STEM_FIXTURE_DIR "${CMAKE_BINARY_DIR}/test-fixtures/stems")
if(Python3_Interpreter_FOUND)
    add_custom_command(
        OUTPUT "${AVGEN_STEM_FIXTURE_DIR}/fixture.json"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/make_stem_fixture.py" --out "${AVGEN_STEM_FIXTURE_DIR}"
        DEPENDS "${CMAKE_SOURCE_DIR}/tools/make_stem_fixture.py"
        COMMENT "Generating the stem test fixture"
        VERBATIM)
    add_custom_target(avgen_stem_fixture DEPENDS "${AVGEN_STEM_FIXTURE_DIR}/fixture.json")
    add_dependencies(avgen_tests avgen_stem_fixture)
else()
    message(WARNING "No Python 3 interpreter: the stem fixture is not generated and the stem tests will SKIP")
endif()
target_compile_definitions(avgen_tests PRIVATE AVGEN_STEM_FIXTURE_DIR="${AVGEN_STEM_FIXTURE_DIR}")
# ADR-1819: the glTF glass fixture (a glass sphere with KHR_materials_transmission/_ior/_volume and its plain control),
# built from nothing by a script, never downloaded or committed.
set(AVGEN_GLASS_FIXTURE_DIR "${CMAKE_BINARY_DIR}/test-fixtures/glass")
if(Python3_Interpreter_FOUND)
    add_custom_command(
        OUTPUT "${AVGEN_GLASS_FIXTURE_DIR}/glass.glb" "${AVGEN_GLASS_FIXTURE_DIR}/plain.glb"
               "${AVGEN_GLASS_FIXTURE_DIR}/glass-blend.glb" "${AVGEN_GLASS_FIXTURE_DIR}/glass-thin.glb"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/make_glass_test_glb.py" --out "${AVGEN_GLASS_FIXTURE_DIR}"
        DEPENDS "${CMAKE_SOURCE_DIR}/tools/make_glass_test_glb.py"
        COMMENT "Generating the glTF glass test fixture"
        VERBATIM)
    add_custom_target(avgen_glass_fixture DEPENDS "${AVGEN_GLASS_FIXTURE_DIR}/glass.glb")
    add_dependencies(avgen_tests avgen_glass_fixture)
endif()
target_compile_definitions(avgen_tests PRIVATE AVGEN_GLASS_FIXTURE_DIR="${AVGEN_GLASS_FIXTURE_DIR}")
# ADR-1720: the Audio Response Lab's fixtures (seven categories, tools/audio_lab/make_fixtures.py), generated into the
# build tree the same way. The causal replay tool (ADR-1725) is a dependency so the live path is scored too.
set(AVGEN_AUDIO_LAB_FIXTURE_DIR "${CMAKE_BINARY_DIR}/test-fixtures/audio-lab")
if(Python3_Interpreter_FOUND)
    add_custom_command(
        OUTPUT "${AVGEN_AUDIO_LAB_FIXTURE_DIR}/index.json"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/audio_lab/make_fixtures.py" --out "${AVGEN_AUDIO_LAB_FIXTURE_DIR}"
        DEPENDS "${CMAKE_SOURCE_DIR}/tools/audio_lab/make_fixtures.py"
        COMMENT "Generating the Audio Response Lab fixtures"
        VERBATIM)
    add_custom_target(avgen_audio_lab_fixture DEPENDS "${AVGEN_AUDIO_LAB_FIXTURE_DIR}/index.json")
    add_dependencies(avgen_tests avgen_audio_lab_fixture)
endif()
target_compile_definitions(avgen_tests PRIVATE AVGEN_AUDIO_LAB_FIXTURE_DIR="${AVGEN_AUDIO_LAB_FIXTURE_DIR}")
# ADR-2230: the labs' synthetic groove (assets/audio/lab-groove-120.wav), which the Integration Lab's e01 plays. It is a
# generated input, listed in assets/audio/manifest.json and never committed; generated here so no checkout -- a fresh
# worktree, the owner's, CI's build job -- has to remember to make it, and checked against the manifest's sha256.
# Without a Python 3 it is not made, and the tests that need it skip with the command in the reason.
set(AVGEN_LAB_GROOVE "${CMAKE_SOURCE_DIR}/assets/audio/lab-groove-120.wav")
# A target (runs every build), not an OUTPUT rule: an OUTPUT that is a link to the owner's copy looks up to date, and
# a rule that does run writes through it. cmake/GenerateManifestInput.cmake removes such a link and makes a real file.
if(Python3_Interpreter_FOUND)
    add_custom_target(avgen_lab_groove
        COMMAND "${CMAKE_COMMAND}" -DFILE=${AVGEN_LAB_GROOVE} -DMANIFEST=${CMAKE_SOURCE_DIR}/assets/audio/manifest.json
                -DNAME=lab-groove-120 -DPYTHON=${Python3_EXECUTABLE} -DGENERATOR=${CMAKE_SOURCE_DIR}/tools/make_test_audio.py
                -DSECONDS=60 -P "${CMAKE_SOURCE_DIR}/cmake/GenerateManifestInput.cmake"
        VERBATIM)
    add_dependencies(avgen_tests avgen_lab_groove)
endif()
# [hygiene] runs the generator script and tools/link-worktree-assets.sh against scratch folders (test_repo_hygiene.cpp).
target_compile_definitions(avgen_tests PRIVATE AVGEN_CMAKE_COMMAND="${CMAKE_COMMAND}")
# ADR-2160: test_install_layout reads the install rules CMake generated (cmake_install.cmake) from the build tree.
target_compile_definitions(avgen_tests PRIVATE AVGEN_BINARY_DIR="${CMAKE_BINARY_DIR}")
# ADR-3204: whether this build's package carries the Beat This! model (cmake/BeatThisModel.cmake).
set_property(SOURCE unit/test_install_layout.cpp APPEND PROPERTY COMPILE_DEFINITIONS
             AVGEN_PACKAGE_HAS_BEAT_THIS=$<BOOL:${AVGEN_HAVE_BEAT_THIS}>)
# Every program avgen_tests spawns is declared through avgen_test_helper, and only through it: the call bakes the path
# into the binary and puts the same target on the list tools/ci/test-support.sh packs for CI's test jobs, which run on
# other machines. Two lists kept by hand went stale (CI's build job was red from 2026-12-20: hython is not named
# avgen_fake_hython on disk). test_install_layout fails a helper path baked in any other way.
function(avgen_test_helper definition target)
    add_dependencies(avgen_tests ${target})
    target_compile_definitions(avgen_tests PRIVATE ${definition}="$<TARGET_FILE:${target}>")
    set_property(GLOBAL APPEND PROPERTY AVGEN_TEST_HELPERS ${target})
endfunction()
# ADR-2321: the attach endpoint's stand-in process tree (the relay, a "claude" parent, a sleeper). Tests only.
if(UNIX)
    # The relay's own file and nothing else: it needs no engine, and linking one would prove less.
    add_executable(avgen_attach_helper "${CMAKE_CURRENT_SOURCE_DIR}/tools/attach_helper.cpp"
                                       "${CMAKE_SOURCE_DIR}/src/api/attach_relay.cpp"
                                       "${CMAKE_SOURCE_DIR}/src/ai/read_guard.cpp"
                                       "${CMAKE_SOURCE_DIR}/src/ai/gemini_guard.cpp"
                                       "${CMAKE_SOURCE_DIR}/src/ai/gemini_watch.cpp"
                                       "${CMAKE_SOURCE_DIR}/src/ai/run_processes.cpp"
                                       "${CMAKE_SOURCE_DIR}/src/ai/file_access.cpp")
    target_include_directories(avgen_attach_helper PRIVATE "${CMAKE_SOURCE_DIR}/src")
    target_link_libraries(avgen_attach_helper PRIVATE nlohmann_json::nlohmann_json fmt::fmt)
    avgen_test_helper(AVGEN_ATTACH_HELPER avgen_attach_helper)
    # U-20: the stand-in for `claude -p` (stream-json, the mcp.json relay, a script). Tests and `--ai-script` only;
    # it links nothing of AV Gen's, as Claude Code does not.
    add_executable(avgen_fake_claude "${CMAKE_CURRENT_SOURCE_DIR}/tools/fake_claude.cpp")
    target_link_libraries(avgen_fake_claude PRIVATE nlohmann_json::nlohmann_json)
    avgen_test_helper(AVGEN_FAKE_CLAUDE avgen_fake_claude)
    # ADR-3400: writes down every byte Studio gives `claude`, to compare with a recording.
    add_executable(avgen_claude_recorder "${CMAKE_CURRENT_SOURCE_DIR}/tools/claude_recorder.cpp")
    target_link_libraries(avgen_claude_recorder PRIVATE nlohmann_json::nlohmann_json)
    avgen_test_helper(AVGEN_CLAUDE_RECORDER avgen_claude_recorder)
    # ADR-3400: the stand-in for Antigravity CLI. It links nothing of AV Gen's.
    add_executable(avgen_fake_agy "${CMAKE_CURRENT_SOURCE_DIR}/tools/fake_agy.cpp")
    target_link_libraries(avgen_fake_agy PRIVATE nlohmann_json::nlohmann_json)
    avgen_test_helper(AVGEN_FAKE_AGY avgen_fake_agy)
    # ADR-2419: the stand-in for `blender-mcp` (and for Blender's one-off empty file), run under the art lane's real
    # sandbox profile. It links nothing of AV Gen's.
    add_executable(avgen_fake_blender_mcp "${CMAKE_CURRENT_SOURCE_DIR}/tools/fake_blender_mcp.cpp")
    target_link_libraries(avgen_fake_blender_mcp PRIVATE nlohmann_json::nlohmann_json)
    avgen_test_helper(AVGEN_FAKE_BLENDER_MCP avgen_fake_blender_mcp)
    if(APPLE)
        target_link_libraries(avgen_fake_blender_mcp PRIVATE "-framework IOKit" "-framework CoreFoundation"
                                                             "-framework CoreServices")
    endif()
    # ADR-3092: the same stand-in as Houdini's hython, alone in a folder of its own (its "installation"), named hython.
    add_executable(avgen_fake_hython "${CMAKE_CURRENT_SOURCE_DIR}/tools/fake_blender_mcp.cpp")
    target_link_libraries(avgen_fake_hython PRIVATE nlohmann_json::nlohmann_json)
    if(APPLE)
        target_link_libraries(avgen_fake_hython PRIVATE "-framework IOKit" "-framework CoreFoundation"
                                                             "-framework CoreServices")
    endif()
    set_target_properties(avgen_fake_hython PROPERTIES OUTPUT_NAME hython
                          RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fake-houdini/bin")
    avgen_test_helper(AVGEN_FAKE_HYTHON avgen_fake_hython)
    # The stand-in for Substance 3D Designer's sbsrender, sbscooker and substance3d_baker (one program, three names), run
    # under the Designer lane's real sandbox profile. It links nothing of AV Gen's; IOKit only to try the GPU.
    if(APPLE)
        add_executable(avgen_fake_substance "${CMAKE_CURRENT_SOURCE_DIR}/tools/fake_substance.cpp")
        target_link_libraries(avgen_fake_substance PRIVATE nlohmann_json::nlohmann_json "-framework IOKit"
                                                           "-framework CoreFoundation")
        avgen_test_helper(AVGEN_FAKE_SUBSTANCE avgen_fake_substance)
        # ADR-3130: the stand-in for Substance 3D Painter's remote scripting (it serves /run.json; it never runs Python).
        add_executable(avgen_fake_painter "${CMAKE_CURRENT_SOURCE_DIR}/tools/fake_painter.cpp")
        target_link_libraries(avgen_fake_painter PRIVATE nlohmann_json::nlohmann_json)
        avgen_test_helper(AVGEN_FAKE_PAINTER avgen_fake_painter)
        # ADR-3131: the stand-in for Substance 3D Sampler's --run-script-silent job (it reads the job; never runs Python).
        add_executable(avgen_fake_sampler "${CMAKE_CURRENT_SOURCE_DIR}/tools/fake_sampler.cpp")
        target_link_libraries(avgen_fake_sampler PRIVATE nlohmann_json::nlohmann_json)
        avgen_test_helper(AVGEN_FAKE_SAMPLER avgen_fake_sampler)
        # Saves a preference through cfprefsd, for the art sandbox's negative test. Links nothing of AV Gen's.
        add_executable(avgen_pref_writer "${CMAKE_CURRENT_SOURCE_DIR}/tools/pref_writer.cpp")
        target_link_libraries(avgen_pref_writer PRIVATE "-framework CoreFoundation")
        avgen_test_helper(AVGEN_PREF_WRITER avgen_pref_writer)
    endif()
endif()
if(TARGET avgen_audio_lab_replay)
    avgen_test_helper(AVGEN_AUDIO_LAB_REPLAY avgen_audio_lab_replay)
endif()
# ADR-2300: one GpuLock waiter, for tests/tools/test_gpu_lock_queue.sh (run by the [gpulock] case). Test-only.
add_executable(avgen_gpulock_probe tools/gpulock_probe.cpp)
target_link_libraries(avgen_gpulock_probe PRIVATE avgen_core)
avgen_set_warnings(avgen_gpulock_probe)
avgen_test_helper(AVGEN_GPULOCK_PROBE avgen_gpulock_probe)
# The list itself: one absolute path per line, read by tools/ci/test-support.sh.
get_property(_avgen_helpers GLOBAL PROPERTY AVGEN_TEST_HELPERS)
set(_avgen_helper_lines "")
foreach(_h IN LISTS _avgen_helpers)
    string(APPEND _avgen_helper_lines "$<TARGET_FILE:${_h}>\n")
endforeach()
file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/test-helpers.txt" CONTENT "${_avgen_helper_lines}")
catch_discover_tests(avgen_tests
    TEST_PREFIX "unit."
    PROPERTIES LABELS "unit"
    DISCOVERY_MODE PRE_TEST)

file(GLOB_RECURSE AVGEN_RENDER_TEST_SOURCES CONFIGURE_DEPENDS rendering/*.cpp support/*.cpp)
if(APPLE)
    # In-process Syphon client for the texture-sharing tests (Objective-C++, ARC).
    file(GLOB_RECURSE AVGEN_RENDER_TEST_OBJCXX_SOURCES CONFIGURE_DEPENDS rendering/*.mm support/*.mm)
    list(APPEND AVGEN_RENDER_TEST_SOURCES ${AVGEN_RENDER_TEST_OBJCXX_SOURCES})
    set_source_files_properties(${AVGEN_RENDER_TEST_OBJCXX_SOURCES} PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
endif()
if(TARGET avgen_gpu AND AVGEN_RENDER_TEST_SOURCES)
    add_executable(avgen_render_tests ${AVGEN_RENDER_TEST_SOURCES}
        "${CMAKE_SOURCE_DIR}/src/app/engine.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/contact_scan.cpp" # ADR-3233: the engine keeps the latest scan
        "${CMAKE_SOURCE_DIR}/src/app/engine_project.cpp" # QA pass 2: engine.cpp's project persistence
        "${CMAKE_SOURCE_DIR}/src/app/engine_save_as.cpp" # ADR-3278: Save As
        "${CMAKE_SOURCE_DIR}/src/app/autosave.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/engine_shader_block.cpp" # ADR-3186: the shader layers as a project block
        "${CMAKE_SOURCE_DIR}/src/app/engine_text_block.cpp" # ADR-3393: words over the picture
        "${CMAKE_SOURCE_DIR}/src/app/transport.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/recent_files.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/render_settings.cpp"
        # ADR-383 split the range out of `RenderSettings`; the unit-test list gained
        # `frame_range.cpp` and this one did not, so `avgen_render_tests` stopped linking --
        # `render_settings.cpp` is on both lists and calls FrameRange::frameCount, ::resolvedEnd and
        # ::validate. Three undefined symbols at the last step of a 100% build, from 61c8117a
        # (2026-09-19) until it was fixed on two branches at once.
        #
        # Worth the lines, because nothing said so and this is the second time a merge has dropped
        # it: this executable is only built on request, the binary already on disk kept running, and
        # a build wrapper reports the shell line's status rather than the compiler's. What it was
        # hiding, for the record: the vortex CPU/GPU parity test (ADR-388) was red underneath.
        #
        # ADR-393 hit it a third time from the other side: build all three targets and check the
        # binaries' mtimes against your sources before trusting a green run (docs/testing.md).
        "${CMAKE_SOURCE_DIR}/src/app/frame_range.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/render_job.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/missing_history.cpp" # ADR-3448
        "${CMAKE_SOURCE_DIR}/src/app/take_render.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/replay_worker.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/offline_worker.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/render_audio.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/contact_sound.cpp"
        # ADR-2159: the one way a render job is built, and the API host's GPU half.
        "${CMAKE_SOURCE_DIR}/src/app/offline_render.cpp"
        # ADR-2341: the hybrid's per-frame trace, which the GPU half's hybrid jobs run.
        "${CMAKE_SOURCE_DIR}/src/app/hybrid_trace.cpp"
        # ADR-2881: `--hybrid`'s settings (the camera among them) are built by a function in this file, which a test calls.
        "${CMAKE_SOURCE_DIR}/src/app/hybrid_cli.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/control_hub.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/settings.cpp" # ADR-3359: the clock device is kept there
        "${CMAKE_SOURCE_DIR}/src/app/project_cleanup.cpp" # settings.cpp names its levels
        "${CMAKE_SOURCE_DIR}/src/app/claude_accounts.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/gemini_account.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/projection.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/live_mode.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/take_player.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/offline_engine.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/rehearsal.cpp" # ADR-3360
    "${CMAKE_SOURCE_DIR}/src/app/rehearsal_sound.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/rehearsal_reach.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/take_recorder.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/take_control.cpp"
    "${CMAKE_SOURCE_DIR}/src/app/take_playback.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/scene_states.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/profile_capture.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/world_director.cpp"
        # The job system is threads and state; no device needed (ADR-064).
        "${CMAKE_SOURCE_DIR}/src/app/job_system.cpp"
        # Generate World: composition on a worker, install on the main thread (ADR-066).
        "${CMAKE_SOURCE_DIR}/src/app/world_builder.cpp"
        # Picking reads the identifier and linear-depth targets, so it lives with the device tests
        # even though its reconstruction maths is pure (ADR-068).
        "${CMAKE_SOURCE_DIR}/src/app/viewport_camera.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/viewport_pick.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/camera_director.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/music_runtime.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/placement.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/output_manager.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/output_manager_gpu.cpp"
        # ADR-3343: the Perform output preview's GPU half and its budget logic.
        "${CMAKE_SOURCE_DIR}/src/ui/studio/perform_target.cpp"
        # ADR-764: a proposed plan's preview stills, rendered from a scratch copy.
        "${CMAKE_SOURCE_DIR}/src/app/director_stills.cpp"
        # ADR-1100: the engine reads and writes the project's live block through these.
        "${CMAKE_SOURCE_DIR}/src/app/interactive_resolution.cpp"
        # ADR-2670: the review panel's real-input test drives Create's notes, which write the workspace journal.
        "${CMAKE_SOURCE_DIR}/src/app/workspace_journal.cpp"
        # ADR-2790: the self-contained real-input test drives Overview over a real session with undo, which
        # needs the edit system, its capture sink and the example index the Home model reads.
        "${CMAKE_SOURCE_DIR}/src/app/edit_system.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/edit_capture.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/ai_edit_sink.cpp"
        "${CMAKE_SOURCE_DIR}/src/app/directing_record.cpp" # ControlPanel (the examples menu test) draws the Director panel
        "${CMAKE_SOURCE_DIR}/src/app/live_mode.cpp" # ADR-3343: the Perform page's click test
        "${CMAKE_SOURCE_DIR}/src/app/examples.cpp")
    avgen_check_std_typeinfo(avgen_render_tests)
    target_include_directories(avgen_render_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(avgen_render_tests PRIVATE AVGEN_GLASS_FIXTURE_DIR="${AVGEN_GLASS_FIXTURE_DIR}") # ADR-1819
    # ADR-2520: test_demo_arms_gpu.cpp runs tools/demo/run-demo.sh against this build's app and fakes.
    target_compile_definitions(avgen_render_tests PRIVATE AVGEN_BINARY_DIR="${CMAKE_BINARY_DIR}")
    if(TARGET avgen_glass_fixture)
        add_dependencies(avgen_render_tests avgen_glass_fixture)
    endif()
    # The interface's send path is tested against the stand-in assistant, as the unit tests' bridge is.
    if(TARGET avgen_fake_claude)
        add_dependencies(avgen_render_tests avgen_fake_claude avgen_attach_helper)
        target_compile_definitions(avgen_render_tests PRIVATE AVGEN_FAKE_CLAUDE="$<TARGET_FILE:avgen_fake_claude>"
                                                              AVGEN_ATTACH_HELPER="$<TARGET_FILE:avgen_attach_helper>")
    endif()
    if(TARGET avgen_fake_agy)
        add_dependencies(avgen_render_tests avgen_fake_agy)
        target_compile_definitions(avgen_render_tests PRIVATE AVGEN_FAKE_AGY="$<TARGET_FILE:avgen_fake_agy>")
    endif()
    # Output windows need the platform layer (SDL); the window smoke test enumerates displays.
    target_link_libraries(avgen_render_tests PRIVATE avgen_gpu avgen_platform Catch2::Catch2WithMain)
    # The Quality Lab's metric engine, so the render -> capture -> analyse path can be checked
    # against frames the engine actually wrote rather than against synthetic ones. The unit ladder
    # proves the metrics respond to a distortion; only this proves they can read a real AOV.
    target_link_libraries(avgen_render_tests PRIVATE avgen_quality_metrics)
    if(APPLE)
        target_link_libraries(avgen_render_tests PRIVATE syphon::syphon "-framework Metal")
    endif()
    avgen_set_warnings(avgen_render_tests)
    # RESOURCE_LOCK, because there is one GPU. Running four GPU tests at once on a single device
    # does not make them finish sooner -- they contend for the same hardware -- and it makes the two
    # that measure *time* rather than pixels (the frame timeline's per-pass attribution, and the
    # non-stalling readback ring) fail intermittently while passing alone. That reads as flakiness
    # in the engine when it is contention in the harness. Unit tests still run in parallel alongside.
    #
    # What RESOURCE_LOCK does *not* do: it is scoped to this one ctest invocation's own scheduler, so
    # it only keeps this project's GPU tests from overlapping *each other*. It has no way to see a
    # second process on the same GPU that ctest did not launch -- another `ctest` run, a render, a
    # second agent's work in a sibling worktree (tools/gpu-lock.sh exists for exactly that case, and
    # a plain `ctest -j4` does not go through it). A test whose assertion is a wall-clock magnitude
    # or ratio is exposed to that no matter how tightly this file locks its own tests against each
    # other, so those tests are tagged `[.perf]` (Catch2's hidden-tag convention) rather than relied
    # on to be robust under RESOURCE_LOCK alone -- `[.perf]` tests never reach catch_discover_tests'
    # `--list-test-names-only` enumeration, so they are absent from `ctest` entirely rather than
    # present-and-flaky; see test_frame_profiler_gpu.cpp's header for which assertions qualify and
    # which don't. Run them deliberately and alone: `avgen_render_tests "[.perf]"`.
    catch_discover_tests(avgen_render_tests
        TEST_PREFIX "gpu."
        PROPERTIES LABELS "gpu" RESOURCE_LOCK gpu
        DISCOVERY_MODE PRE_TEST)
endif()

# The binary, launched the way a batch render launches it.
#
# Everything above tests libraries. Nothing tested the application itself, and that gap had a cost:
# a theme call in the headless branch dereferenced a null `imgui_` -- which is only constructed
# alongside the window -- and took down every `--headless` render, the `--render` batch path and
# tools/review_frames.py, while the whole suite stayed green. No unit test can catch that, because
# the fault is in how `Application` wires itself together when there is no window.
#
# So this runs the real binary and asks it for one frame. It needs a GPU, like the gpu-labelled
# tests, and it takes the same lock for the same reason.
if(TARGET avgen)
    add_test(NAME gpu.the-binary-renders-a-frame-headless
             COMMAND avgen --headless --example Hyperspace --frames 1 --fps 30 --size 320x180
                     --capture "${CMAKE_CURRENT_BINARY_DIR}/headless-smoke.png")
    set_tests_properties(gpu.the-binary-renders-a-frame-headless PROPERTIES
        LABELS "gpu" RESOURCE_LOCK gpu TIMEOUT 180)
endif()
