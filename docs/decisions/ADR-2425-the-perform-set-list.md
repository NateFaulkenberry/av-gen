# ADR-2425: The Perform set list: the performer's own projects, cued only by the person

- Status: Accepted (2026-12-08), ui/114-f6-setlist (Studio UI overhaul plan Phase F, piece F-6; owner decision Q4,
  2026-12-07).
- Builds on ADR-1063 (the live scene switcher), ADR-1705 (mapped Next and Previous), ADR-2411/2412 (the per-tool live
  policy), ADR-2416 (the Perform screen).
- Code: `app/set_list.*` (the list, who may cue, what an entry says), `app/settings.*` (`live.setList`),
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
4. **An entry whose file is gone says "file not found"** and cannot be cued. Nothing else is said of an entry. The first
   version also warned "cold: the first cue may hitch while shaders compile", from a ledger of loads this machine had
   done; the owner had the note removed on 30 December 2026, and the ledger (`live.warmed` in the settings) is no longer
   read or added to. A cue can still hitch on a scene this machine has not run; a loading bar is the planned cure.
5. **Perform shows the list** above the performer controls: rows with the entry playing marked, Cue buttons, Previous and
   Next, and the hint. An empty list says where to add projects (Show setup, F-8).

## Consequences

- A machine with no set list has no Page Up / Page Down scene switching until the person adds projects. That is the point
  of Q4.
- Opening a project once before the show (from Show setup or by hand) compiles its shaders, so its first cue does not
  wait for them.
