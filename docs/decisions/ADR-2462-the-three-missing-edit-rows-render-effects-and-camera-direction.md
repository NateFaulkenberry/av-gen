# ADR-2462: The three missing Edit rows: render settings, effects and the camera's direction

- Status: Accepted (2026-12-10), ui/114-e14-gaps
- Uses: ADR-2397 (`document.patch {project}`, block by block), ADR-2422 (the inspector's sections and gestures),
  ADR-2434 (catalogue-titled history entries), ADR-2460 (the pointer-to-editor table).
- Amends: ADR-2397 (`autoDirector` is a patchable block), ADR-2460 (three pointers that landed on nothing now land on a
  row, and a test sweeps the table).
- Code: `src/ui/edit/{render_edit_logic,direction_logic,effects_logic,landing_logic,pointer_editor,handoff_logic}.*`,
  `src/ui/workspace/{project_fields,edit_direction,edit_effects,render_workspace,edit_inspector}.*`,
  `src/app/{engine_project,edit_capture}.cpp`, `src/api/document_tools.cpp`.
- Tests: `tests/unit/test_ui_e14_gaps.cpp`, `tests/unit/test_project_patch.cpp`.

## Context

The E-15 coverage audit found three of the nine E-14 rows not live in Edit: the render codec, quality, supersample and
AOVs were read-only text with a tooltip that said they would unlock "once the project patch lands"; a project's effects
(and a light's stack) were sent to Advanced; and the pointer table sent `/autoDirector` to Edit's Camera section, which
listed only `camera/` parameter rows, so the jump landed on nothing.

## Decision

- **Render settings are rows in the Render workspace's Settings.** Codec (the list the machine can encode, from the same
  decision Advanced uses), quality (0 to 100), supersample (1 to 2, to the nearest 0.05) and the AOV set (one box per pass,
  kept in the build's order, never a typed list). Each is `document.patch {project}` on `/render/<key>`, opening with a
  `test` of the value read, so a stale read is refused whole. One edit is one history entry ("Render quality: 55").
- **Effects are a section of the inspector, under what owns them.** The Environment shows the World's stack, an object its
  own, the camera its own, a light its own. A card has an Enabled box and the type's Main and timing rows as ordinary
  `fx/<id>/<leaf>` property rows (the kit's gesture, one entry, the live-show refusal). Add, remove and move up or down
  are one patch of the whole `effects` block each, made by running `effect_stack.hpp`'s own add, remove and move on a copy,
  so Edit and Advanced cannot disagree about what a move does; it opens with a `test` of the block as read. The Add menu is
  `addEffectMenu(target)`, so an owner is only offered what it can take. The pointer table's `/effects` (project and scene)
  lands on the World's stack.
- **The camera section has Direction and Shot spans.** Direction is `autoDirector`: shot mode, the three shot-length
  limits, the camera and view-swing limits, shots per subject, song freedom and seed. A value the engine would refuse is
  refused in the row first, in the engine's own words, leaving no history entry. Shot spans are `cameraShotSpans`: start,
  end, travels, spotlights, remove, and add at the playhead.
- **`autoDirector` is a patchable project block.** The audit said none of the three waited on the engine; this one did:
  `document.patch {project}` refused `/autoDirector` with no tool that owned it. It joins the table (`projectBlock`,
  `checkProjectBlock`, `applyProjectBlock`, the edit capture's block list), is always written as the whole block (a
  default is the settings a person sees), and is undone by the same "blocks" record as the others. The save still omits it
  at its defaults, so an untouched project stays byte-stable.
- **Every pointer routed to Edit or Render lands on a drawn row.** `landing_logic` is one table of the pointers each section
  draws rows for, kept beside the logic the drawing takes its rows from; a test sweeps one concrete pointer per rule of the
  table through it. A new rule whose section draws nothing for its pointer fails the build's tests.
- **An effect added in Edit comes with its default audio routes, when Edit asks.** `document.patch {project}` takes an
  optional `defaultRoutesFor: [effect ids]`, off unless named. Edit's Add sends the new id; the call then runs
  `Engine::addDefaultEffectRoutes`, the same function the Effects panel's "+ Add Effect" calls, inside the same
  transaction, so the effect and its routes are one history entry and one undo. Applying the `effects` block itself attaches
  nothing: a rollback, an undo or redo, a restore, or an agent that writes `effects` and `routes` together never gets
  routes on top of the ones it brings (a test removes an effect, undoes and redoes it, and the route list is identical).
- **Refusals.** Every write is gated by `transaction.begin` and `document.patch`, so during a show the controls are drawn
  disabled with the catalogue's reason.

## Not done

Effect rows are the Main page and the timing rows: the Advanced page, the endpoint pickers and
presets stay in Advanced. A span's subject is shown, not edited. A bare `/effects/<n>` shows the World's stack, not the
owner of effect n.
