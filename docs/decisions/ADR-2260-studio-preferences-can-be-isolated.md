# ADR-2260: AVGEN_PREFS_DIR isolates a run from the person's preferences

- Status: Accepted (2026-11-27), ui/114-shell (Studio UI overhaul, Phase B M1; plan `114-studio-ui-overhaul/03-phase-a/PHASE-A-PLAN.md`)
- Code: `platform/preferences_path.*`, `platform/window.cpp` (`preferencesDirectory`)

## Context

Phase A's captures ran the real app against the owner's preferences folder and changed his layout and his Recent
list. Every run of the app in the UI programme (captures, ui-scripts, manual checks) needs a preferences folder of its
own, and `HOME=<scratch>` was the only way to get one.

## Decision

1. `platform::preferencesDirectory()` returns the folder `AVGEN_PREFS_DIR` names when it is set and not empty, made
   absolute once and created when missing. Everything Studio keeps per person already reads this one function: the
   Recent list, `layout.json`, the ImGui ini, `settings.json`, `midi-rig.json` and the assistant's `projects/` folder.
2. An override that cannot be made a folder gives **no** preferences folder (the empty path callers already read as
   "none"), never the person's own: a run that asked to be isolated must not fall back.
3. The rule is `platform::preferencesOverride`, SDL-free, so the CPU suite checks it.

## Consequences

- Every capture and scripted run in the programme sets `AVGEN_PREFS_DIR`; the command-line reference lists it.
- The cache directory (`cacheDirectory`, deletable) is not moved: it holds no person's state.

## Revisit triggers

- A preference that is stored somewhere other than `preferencesDirectory()`.
