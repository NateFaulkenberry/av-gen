# ADR-2293: the Studio shell: workspaces with their own dock trees, a project bar and a status bar of engine facts

- Status: Accepted (2026-11-27), ui/114-shell (Studio UI overhaul, Phase B M2; plan sections 3 and 6, A4 4.4 and 4.5)
- Code: `ui/shell/shell.*`, `ui/shell/status_logic.*`, `ui/studio/store.*` (scratch, `onWorkspaceChanged`),
  `ui/editor_shell.cpp` (the region plan), `platform/window.*` (minimum size), `app/application.*`
  (`initStudioShell`, `drawStudioShell`, `--workspace`)

## Context

Studio launched into one dockspace of 21 panels with a status bar of GPU numbers. The approved plan has Home, six
workspaces and Perform, and a status bar that states engine facts only.

## Decision

1. **One dock tree per workspace**, each a `DockSpace` with its own id (`ws/<key>`), all submitted every frame and the
   hidden ones `KeepAliveOnly`, so a switch is one frame and rebuilds nothing. Advanced hosts the canvas and every
   legacy panel, unchanged. The other five show a labelled empty state until their owners fill them. Home shows when
   no project is open.
2. **Scratch work.** With no project file but real work (a command-line `--audio`, scene or ui-script run, or the
   person's "Continue without a project"), Advanced is the one workspace allowed, labelled "Scratch: not saved".
3. **Landing** goes through `LandingRules` (A1 replaces the rule): another project lands in its last workspace or
   Overview, nothing open goes Home. `--workspace <name>` overrides it once; a capture with `--capture-ui-panel`
   implies Advanced.
4. **The project bar:** the project's name and the unsaved dot (`revisions.dirty`), the workspace switcher, Go to
   Anything, the show chip (`live`, from `session.info.show`, with the GPU lock in its tooltip), Perform (disabled until
   Phase F).
5. **The status bar**, from the store only: saved or unsaved with the revision, the show, the GPU lock and its holder,
   jobs (held and paused named as states), agent activity, a slot for the project's asset state (drawn only when the
   engine reports it), the playhead in mono, the notification bell, and the frame rate opening a popover with the
   measurements the old bar showed. The least important items drop first.
6. **Toasts and the notification centre** from the store's notifications slice; no toasts over Perform.
7. **One app-modal policy** (`kit::ModalPolicy`); the unsaved-changes prompt holds it.
8. **A 1280 x 720 pt minimum window**, and the Advanced dock layout's sides in points for the size class.

## Consequences

- The Advanced dock tree has a new id: the first launch builds its default layout once.
- While a non-Advanced workspace is shown the world is still rendered at the last canvas size; drawing nothing for a
  workspace with no canvas (Overview) is A3's viewport work.

## Revisit triggers

- A1, A2, A3 and A5 filling the workspaces; Perform (Phase F).

## Amendment (Phase C1, 2026-12-06): the agent and jobs items

The status bar's agent item reads the task's phase and step: "Claude working: <step>" (the request until the first
tool), "Claude paused", "Claude held: <request>", "Claude: needs your decision"; it is cut at 36 characters and tinted
as a waiting state when it is not Working. The jobs item keeps "Jobs N, <phase> NN%" and gains a tooltip listing up to
five unfinished jobs from the merged JobFeed (ADR-2267) and a "+N more" count. Both click: the agent item opens Create;
a job opens where its output lands (the assistant's in Create, the others in Advanced's Render panel until the Render
workspace exists), through `ShellHost::revealPanel`. The text and targets are in `status_logic` (`agentText`,
`agentTip`, `jobsTip`, `agentTarget`, `jobTarget`) and are tested without ImGui. Gap: the engine has no host-scoped
`job.list` (E29/U-10), so the feed still reads the three tables through adapters, and a job carries no output path, so
a click goes to the place, not to the file.
