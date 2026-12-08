# ADR-2425: The Perform set list: the performer's own projects, cued only by the person

- Status: Accepted (2026-12-08), ui/114-f6-setlist (Studio UI overhaul plan Phase F, piece F-6; owner decision Q4,
  2026-12-07).
- Builds on ADR-1063 (the live scene switcher), ADR-1705 (mapped Next and Previous), ADR-2411/2412 (the per-tool live
  policy), ADR-2416 (the Perform screen).
- Code: `app/set_list.*` (the list, who may cue, cold or warm), `app/settings.*` (`live.setList`, `live.warmed`),
  `app/application.cpp` (`cue`, `setListChanged`, `noteWarmProject`), `ui/studio/set_list_view.*`,
  `ui/workspace/perform_workspace.*`.
- Tests: `tests/unit/test_set_list.cpp`.

## Decision

1. **The set list is the performer's own projects.** An ordered list of absolute project paths, kept in this machine's
   settings beside the devices (never in a project). ADR-1341's list of every live example is withdrawn:
   `liveSceneList`, `liveSceneIndex` and `liveSceneLabel` are deleted, with no alias. The built-in Live examples will leave
   the app and the repo; nothing in the list depends on them.
2. **Ways to cue**, all through `Application::cue`: the set list's Cue, Previous and Next buttons in Perform, Page Up and
   Page Down (the only keys Perform lets through), a MIDI program change (program n is entry n mod count), and a mapped
   Next / Previous action. The Live panel's Scene dropdown reads the same list. A cue is `switchLiveScene`: from one listed
   project to another it opens straight in carrying the performer's response (ADR-1063); from any other project it is an
   ordinary open.
3. **Cues come only from the person.** `CueSource` names every way a cue can arrive; `cueRefusal` refuses `Agent` and
   `External`. There is no tool that cues, and the live policy already holds `project.open` as Never for the assistant and
   every external session during a show (ADR-2412), so there is no second door; `test_set_list.cpp` pins both.
4. **The cold-cache warning.** A cue is a project load and can hitch while shaders compile for a scene this machine has
   not run. Each entry says so: "cold: the first cue may hitch while shaders compile". "Warm" is a ledger of loads this
   machine has done, stamped with the project file's and the executable's modification times, so an edited project or a
   rebuilt app is cold again (conservative on purpose). An entry whose file is gone says "file not found" and cannot be
   cued. U-16 (precompiling before a cue) would remove the warning; it is not built.
5. **Perform shows the list** above the performer controls: rows with the entry playing marked, Cue buttons, Previous and
   Next, and the hint. An empty list says where to add projects (Show setup, F-8).

## Consequences

- A machine with no set list has no Page Up / Page Down scene switching until the person adds projects. That is the point
  of Q4.
- The ledger only learns of a project when it loads while listed; a first cue of a never-opened entry is the hitch the
  warning is for. Opening it once before the show (from Show setup or by hand) warms it.
