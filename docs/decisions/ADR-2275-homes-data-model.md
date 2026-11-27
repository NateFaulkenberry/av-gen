# ADR-2275: Home's data model

- Status: Accepted (2026-11-27), ui/114-project (Studio UI overhaul, Phase B, specialist A1; plan `114-studio-ui-overhaul/03-phase-a/PHASE-A-PLAN.md`)
- Code: `ui/studio/home_model.*`

## Context

Plan section 3 and A1 section 4.4: when no project is open, Studio shows Home: New project, Open, Continue, Recent
(missing kept), the examples catalogue (Live, Offline, All) and Start here.

## Decision

`buildHome(recent, examples, options)` is a pure function. Recent cards carry the name (the folder added when two
projects share a name), the location with `~`, last-opened text and a missing mark. Continue is the newest present
project. Examples are grouped by family in index order, filtered All, Live or Offline, hidden entries left out, each
with its readiness from `app/examples` (No audio still opens; Needs generating or Missing files disables Start and
Open, with the command that makes the files). The Start here cards drop "Describe a world" in manual-only mode. A
first run (no recent projects) explains what a project is and where new ones go.

## Consequences

- The Home drawing code decides nothing.

## Revisit triggers

- Recent thumbnails from `output.list` (API level 3).

## Amendment (Phase B step 2): the surfaces

- Code: `ui/studio/project_surfaces.*` (Dear ImGui), `ui/studio/overview_model.*` (ImGui-free); `ui/settings_panel.*`

1. Home (when the application state is Home), the New-project sheet, the flows' questions, the Open-failed sheet
   (Check this project, Show in Finder, Copy details, Open another), the failure sheets, the banners (Scratch,
   Read-only, Example, Degraded with Review and Dismiss), the Opening overlay and Overview are drawn from the
   controller's models. Their look is a placeholder in plain ImGui until the shell's kit lands.
2. Until the shell's workspaces exist, Home and Overview fill the body in front of the legacy dock, and Overview's
   "Go to the editor" switches to Advanced (the legacy panels).
3. Overview reads only: the application state and `project.get_state`. Latest results say "not in this build" until
   `output.list` (API level 3).
4. Settings > General gains Projects (the new projects folder, with a note that only the default folder is writable
   in this build) and Agents (manual-only).
