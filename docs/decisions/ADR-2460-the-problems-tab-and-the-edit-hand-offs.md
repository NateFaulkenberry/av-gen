# ADR-2460: The Problems tab, and the hand-offs into Edit: one pointer table, one plan for what opening an editor does

- Status: Accepted
- Date: 2026-12-09
- Programme: Studio UI overhaul (114), Phase E (pieces E-10 view and E-13); builds on ADR-2406 (the pointer table and the
  Problems merge), ADR-2422 (the inspector sections Go to lands in)

## Decision

1. **The Problems tab.** It shows what the pointer table and the merge model (ADR-2406) already decide: the open
   warnings the project loaded with, the findings of an on-demand Validate, and the findings of a patch the engine
   refused. Each row says what it is in plain words (`problemKind`: "Missing file", "Dead route", "Route may not work"), the
   engine's own sentence, and a Go to button. The route audit's verdicts (dead routes, routes that may not do what they
   say) are their own group under a heading, below the errors and warnings. A result the project has moved past is marked
   as an older check, not dropped.
2. **Validate is one call, in one place.** `EditWorkspace::validate` is the only caller of `project.validate`; it reads
   the availability cache's gate for the button, so a show refuses it with the engine's reason (a job competes with the
   live frame), shown under the button. When the engine makes validation a cancellable CPU job, the call and its completion
   in that function are what change.
3. **A refused patch tells Problems.** The inspector's own `document.patch` edits (a light added, renamed, duplicated,
   removed) hand a refusal's `details.findings` to the tab and say so in their note.
4. **What opening an editor does is one pure plan.** `planGoTo` turns the pointer table's `EditorTarget` into one of: select
   a node, a light, the environment or the camera; show a parameter first; bring Edit's Modulation, Timeline or Audio tab
   forward; ask Studio for another workspace (Inspect's Assets, Render, Advanced); or open nothing with a note (a pointer
   no editor owns says to open Advanced, never a wrong editor). `EditWorkspace::open` applies it. Go to in Problems,
   Inspect's Edit button and Create's change rows all end there.
5. **Inspect's Edit button** opens Edit on the same selection at the section that owns it (`editHandoff`): a node, a
   light, the camera or the environment, or a stem (Audio). Files, results and the elements Edit does not own are
   disabled with a reason. The selection is the one selection (ADR-2364), so there is nothing to copy across.
6. **Create's change rows** reach their editor through the same table: a node row is `/nodes/<index>` of the scene (the
   index in the scene's node list), a Look row under scene, lights or camera is that section, a Reactivity row is the
   project's `/routes`. A row no editor owns (a file, a node the change removed) has no Edit button.

## Consequences

- The three entrances agree because they share the table and the plan; a new editor is one rule in the table and one case
  in the plan.
- A route's own Go to opens the Modulation tab, not the route: the change set carries no route index.
