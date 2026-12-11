# ADR-2481: a shot has no subject of its own, a song section has no freedom of its own, and the camera lock is always on

- Status: Accepted (2026-12-11), ui/114-g9
- Builds on ADR-947 (the authored cut), ADR-249 (Song freedom), ADR-391 (the editor viewpoint).
- Code: `src/scene/camera_rig.{hpp,cpp}` (`CameraShot::subject` removed), `src/scene/authored_cut.{hpp,cpp}` (`shotSubject` removed;
  a shot is about its camera's subject), `src/app/song_plan.{hpp,cpp}` and `src/app/song_director.cpp`
  (`SongPlanSection::autonomy` removed; the film-wide `autoDirector.autonomy` governs alone), `src/ui/ui_logic.hpp`
  (`viewportMayReleaseDirector` loses its `locked` argument), `src/app/application.{hpp,cpp}` (`cameraLocked_` removed).
- Tests: `tests/unit/test_authored_cut_focus.cpp`, `tests/unit/test_song_director.cpp`, `tests/unit/test_song_mode_section_types.cpp`,
  `tests/unit/test_camera_director.cpp`.

## Context

Owner decisions D2 and D5 (2026-12-11): cut the shot "focuses on" picker (0 uses in any example scene), the lock toggle (nobody
changes it) and the per-section Song freedom (disabled whenever the film has Sequencer sections, which every current Song
project has). No compatibility shims: the fields go, and the example scenes lose them.

## Decision

The three fields are cut outright. `CameraShot` writes and reads no `subject`; the effects that gate on the authored cut read the
camera's aim node, else its follow node. A song plan section writes and reads no `autonomy`; the director's freedom is the
project's `autoDirector.autonomy`. The film's camera is always protected from an incidental gesture; the deliberate route is
Camera > Disable Auto-director.

`examples/world/glowmere-valley-2-multicam.json`, `examples/effects/ufo-stack.json` and `examples/world/glowmere-valley-2-song.json`
lose every section `autonomy`. The effective freedom was `min(section, film)`: multicam and ufo-stack have film `locked` (unchanged);
GV2-song had sections `guided` under film `expressive`, so its film `autonomy` is now `guided`, which is what it effectively was.
`tools/make_song_demo.py` writes the same.

## Consequences

A project that names `autonomy` on a section reads without it (the key is ignored) and directs at the film's freedom, which for
a default project (film `expressive`, sections `guided`) is more freedom than before. A project saved with a shot `subject`
loses it on the next save.

## Revisit triggers

None.
