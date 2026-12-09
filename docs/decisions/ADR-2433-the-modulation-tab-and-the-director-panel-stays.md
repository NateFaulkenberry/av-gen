# ADR-2433: the Modulation tab (E-6), and the Director panel stays (G-6)

- Status: Accepted (2026-12-08), ui/114-e6
- Programme: Studio UI overhaul (114), Phase E piece E-6 and Phase G piece G-6; builds on ADR-2406 (the kit and the
  gesture), ADR-2410 (the Edit workspace's frame), ADR-2411 (the live policy), ADR-2397 (E1)
- Code: `src/ui/edit/modulation_logic.*` (the rows, the chain read as stages, the draft, the source groups, the remove
  confirm), `src/ui/edit/modulation_session.*` (`DepthGesture`, `RouteWrites`), `src/ui/workspace/modulation_tab.*` (the
  tab), `src/ui/workspace/edit_workspace.*` (the tab is wired in; "Show in Modulation" focuses it), `src/ui/editor_layout.cpp`
  (the Director's `whyItStays`).
- Tests: `tests/unit/test_ui_modulation.cpp` (`[adr2433]`), `test_editor_layout.cpp`.

## Context

Edit's bottom tab Modulation said "in Advanced for now". Plan E-6 asks for the routes, a route made with a chain, a depth
gesture, a remove with a confirm, a source picker and the property row's route badge landing here. Plan G-6 asks whether
the legacy Director panel is now redundant against the C1 decision cards.

## Decision

**The tab.** Left, the project's routes (`modulation.list`, revision-keyed, the same read the property rows' route badge
uses); right, a New route form (a column beside the list when the tab is wide, below it when not).

- A row: on/off (`modulation.set_depth {enabled}`, one entry), "source -> target" with the route audit's verdict
  (`[dead]`, `[hazard]`, its reason in the tooltip) and "not bound", a depth slider, and Chain / Copy / Remove.
- **Depth is one `GestureTransaction`** (`DepthGesture`): press opens "Depth: source -> target", a drag sends the latest
  value once per frame, release is one history entry, Esc sets the before value back and commits nothing (as the property
  row does, so no whole-document rollback). The depth is clamped to the tool's -8..8 before it is sent.
- **Remove** is two clicks inside the row: Remove arms "Remove? Yes / No"; only Yes sends `modulation.remove`. The confirm is
  tied to the route's index AND identity, and drops when a re-read shows a different route at that index (a removal
  shifts indices; an agent may have edited). A route a graph or an entity made has Remove disabled with the reason
  (the tool refuses it too).
- **New route**: a source picker (`signal.list`, searchable, grouped by the first name segment, events marked), a target
  picker (`parameter.search` with `modulatableOnly`), depth, op, polarity and an optional chain (delay, gain, offset,
  curve, clamp, threshold, attack and decay, envelope, remap). The draft is checked by the engine's own chain reader
  (`params::chainFromJson`), so the limits are the engine's, and Make route says what is missing. The create's own
  warnings (a route that binds and does nothing, ADR-2179) are shown after it.
- **Badge links.** "Show in Modulation" (the property row's route badge or menu) filters the list to that target and
  starts the form's target there; "Show all" clears it.
- **Live policy.** Every control reads `availability.gate(tool)`: `modulation.create`, `modulation.remove` and
  `modulation.set_depth` (with `transaction.begin` for the drag) are Paused or Never during a show, so they draw disabled
  with the gate's reason (the overlay's, which matches the catalogue's `liveShow` and `liveShowWhy` tool for tool,
  ADR-2411) and a refused write is never queued. No table of its own.

**A route's chain is read-only.** E1 landed (`document.patch {document: project}`) but it refuses `routes`: "a patch that
touches any other key (`parameters`, `routes`, `timeline`, the scene, the environment) is refused with the tool that owns
it", and no route tool changes a chain (`modulation.set_depth` takes a depth and an on/off). So the chain is shown as the
stages that differ from a fresh chain, in the order the engine runs them, with "Copy": the form is filled from the route,
the person changes it, makes the new route and removes the old one (two history entries). A test pins the gap (the patch is
refused), so it fails when the engine closes it. Closing it takes a route-edit tool or `routes` as a patchable block with
U-14 coverage; the tab then edits in place (E-14's "route chain edit").

**G-6: the Director panel stays.** The C1 decision cards (ADR-2360, amended; `create_decision_logic`) answer an engine
hold: a save-or-discard or yes/no question raised by a tool call, and a show hold. They carry no plan. The Director panel
is the only surface for a proposed plan: its items marked ok / warning / blocked, what it changes, Preview and End preview,
Accept and Reject, the preview stills, the UFO set-piece revisions, the recorded plans and their reactivity, and the
follow-up request. Retiring it would lose those, so it stays, with a reason in the registry (`whyItStays`, ADR-2398's G-2).
The parity table is in the review folder (`41-e6-modulation/g6-parity.md`).

## Not done here

Editing a route's chain in place (an engine gap, above), a route's component and polarity after creation, the drawn
signal values in the source picker, and the stem-aware shortcuts (a source "from stem..." list) of the Advanced panel.
