# ADR-2368: Go to Anything finds nodes (@) and assets (#); notes open their node in Inspect

- Status: Accepted
- Date: 2026-11-30
- Programme: Studio UI overhaul (114), Phase D1 (plan section 5.7; A3 section 7)

## Decision

- Cmd+K's `@` lists nodes from `scene.find_nodes {query, limit 50}` and `#` lists assets from
  `asset.search {query, limit 50}`. The shell asks Inspect's finder every frame the palette shows such a query
  (`ShellHost::find/found/choose`); the finder sends one call once the text has been still for 150 ms, only when it
  changed. Rows answering an older text show beside a "Searching..." row; "1 of 3 nodes shown: type more" when
  capped; with no project the rows are the old disabled line. `/` (parameters) stays "not in this build".
- Choosing a node selects it, reveals it in the outline and shows Inspect. Choosing an asset opens its detail in
  Inspect; nothing loads.
- `InspectWorkspace::openNote({node})` is the hook C1's notes will call; until they exist it is the stub that selects
  the node and shows Inspect.
- Captures: `--capture-ui-open palette:<query>` opens Go to with the query typed; `inspect-demo:<stage>` scripts the D1
  acceptance demo up to a stage and logs each step; `inspect-bottom:stems` brings Stems forward.

## Amendment (Phase C1, 2026-12-06): the hook is wired

- Create's notes list calls `InspectWorkspace::openNote({node})` (through `CreateWorkspace::openNote`, bound by the
  application) for a note that is snapped to a node still in the scene; a note that is unsnapped, or whose node was
  removed, offers nothing to open and says why.
- `openNote` and `revealNode` share one function, `ui::openNodeInInspect(store, node)` (selection_logic): the node
  becomes THE selection (ADR-2364) and Inspect is shown; with no project, or an unnamed node, nothing changes. It is a
  free function so the CPU suite checks it (`[ui][notes][inspect]`).
- Picking a node for a note never touches the selection: the viewport's Note tool asks the same id target and resolvers
  as a click (`Application::serviceViewportPick`), in a note mode that answers the notes with a name; a result image
  uses `render.probe {time}`'s rectangles (`nodeAtPoint`: the smallest one under the point).
