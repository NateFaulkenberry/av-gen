# Timeline Hierarchy and Visibility: Phase 0 report and plan

Phase 0 of the owner's spec (`118-timeline-hierarchy/00-spec.md`, section 11, items 1-10). Research only: no production
code changed. Base: `origin/main` 7a3e5cda0, branch `eng/timeline-hierarchy`. ADR range reserved: 2900-2929.

**Revision 2 (owner decisions, 2026-12-17).** All nine recommendations in section 10 are approved, except the scene
hierarchy: it is removed from v1 entirely (no Scene Hierarchy mode, no automatic groups, no scene sync, no "copy scene
grouping", no parent/crowd mapping, no Neon Dreams builder change). Every group is made by hand: create and nest groups
to any depth, rename, reorder, collapse and expand them, drag tracks into and between groups, group the selected
tracks, move a track out, and delete a group without deleting its tracks or their animation. The old Phase 3 is
deleted and the phases after it are renumbered. Section 3 is kept as a record of what was found, not as work.

Short version (Phase 0, as written; see the revision above):

- The Advanced timeline is the legacy **Sequence panel** (`ui::SequencePanel`), one hand-drawn strip. Its "tracks" are
  five fixed lanes (Sections, Audio, Shots, Overlays, plus the ruler/markers) and **one lane per `seq::Actor`**. The
  actor lanes are the only lane kind that comes in hundreds, so they are what grouping is for.
- **An actor has a stable identity**: `Actor::id`, unique (validated) and not renameable in the UI. Nothing else needs
  an id for v1. Clip cues have none (index in a time-sorted list), and they do not need one.
- **Organization metadata goes in a new top-level project block**, not in `sequence`, and not in the scene file.
  The `sequence` block is regenerated wholesale by Neon Dreams' builder and its reader drops unknown keys; every
  sequence edit re-bakes on undo. A project block is kept verbatim by older builds, survives ND regeneration, and is
  undone through the existing project-blocks record without a re-bake.
- **The undo path exists already**: `document.patch {project}` on a patchable block lands as one history entry
  (ADR-2397 blocks record), which is how the Edit workspace tabs write. The Advanced panel gets the operator session
  client and writes the same way.
- **Current cost** (section 7): Neon Dreams' 205 actor lanes cost about 0.4 ms of UI CPU per frame in Studio; 500
  tracks with 10k clip cues cost about 2.7 ms, because every lane and cue is drawn whether visible or not (about 9 are).
  Aggregation for collapsed lanes measures under 0.3 ms to rebuild at that size.
- Five phases after the revision, about 7 engineer-weeks; the owner's decisions are in section 10.

---

## 1. Where the timeline lives, and the second one

| Surface | Where | What it shows | How it writes |
|---|---|---|---|
| **Advanced > Sequence panel** (the spec's target) | `src/ui/sequence_panel.{hpp,cpp}` (4,513 lines); hosted in `ControlPanel::draw`, `src/ui/control_panel.cpp:613-623`; docked bottom by default (`src/ui/editor_layout.cpp:37`) | ruler + beat ticks + Section/Cue markers, Sections, Audio, Shots, one lane per actor (clip cues), Overlays | edits `engine.sequence()` in place, pushes a whole-sequence `TimelineChange` to `app::EditSystem` (`sequence_panel.cpp:2413-2437`) |
| Advanced > (inspector area) **Timeline tab** | `ControlPanel::drawTimelineTab`, `control_panel.cpp:2547` | the parameter timeline (`timeline.tracks`) as a flat ImGui tree list, one row per track, curve preview | direct engine edits |
| **Edit workspace > Timeline tab** (Timeline-lite, ADR-2428) | `src/ui/workspace/edit_timeline_tab.*`, logic `src/ui/edit/timeline_logic.*` | a ruler (shots, markers, key dots) and Shots / Markers / Keys lists | the engine API only: `document.patch {project}` and `sequence.*` / `sequencer.*` tools through `edit::DocumentEditor` (`src/ui/edit/document_edit.hpp:1-17`) |

The two "timelines" are not two implementations of one thing: Timeline-lite is a list editor with no actor lanes.
ADR-2293 keeps legacy panels only in Advanced and forbids a new and a legacy panel for the same domain in one workspace
(`src/ui/shell/workspaces.hpp:65-67`). So: **build the hierarchy once**, as ImGui-free model + logic in its own files,
persisted through the engine's project document; draw it in the Sequence panel. The Edit tab can read the same block
later (its lists could group by it) without a second model.

**How lanes are discovered and drawn today.** Nothing is "discovered": `drawStrip` reads `engine.sequence()` every
frame (`sequence_panel.cpp:722`). Geometry is one pure struct, `ui::StripLanes` (`src/ui/ui_logic.hpp:500-597`): fixed
lanes, then `actorCount` equal-height actor lanes; `stripLanesFor` (`ui_logic.hpp:615`) sizes them from one vertical
zoom. Drawing and hit-testing both read it (the ADR-103 rule). Details that matter for this work:

- Every actor lane and every clip cue is visited every frame (`sequence_panel.cpp:1203-1259`); off-screen lanes are
  not skipped (only horizontally off-axis blocks are). No virtualization.
- A lane's clip blocks are cue-to-next-cue spans (to end of piece for the last), `sequence_panel.cpp:1224-1228`.
- The strip compresses lanes to fit the panel, floor 0.66 (`kMinLaneScale`, `sequence_panel.cpp:117`, applied at
  757-764); below that **the whole panel scrolls** (no child region, no `BeginChild` in the file): with Neon Dreams'
  205 actors the strip is several thousand points tall, the ruler scrolls away with it, and the inspector sits under the
  last lane (`draw()`, 154-185). See the capture in section 7.
- Lane header column: 112 pt gutter (`kGutterWidth`, line 65), hidden below a 400 pt wide panel (line 738); actor header
  is the id plus a visibility dot (1216-1225).
- The strip is one `InvisibleButton` (line 770); its lanes are invisible to the Studio E2E item registry, which finds
  real ImGui items by window and label (`src/ui/e2e/item_registry.hpp`). Tests drive it by coordinates from
  `SequencePanel::stripRect()` (`sequence_panel.hpp:122`, used by `src/app/ui_script.cpp:702` etc.).

## 2. Track types, owners and identity

`seq::Sequence` (`src/seq/sequence.hpp:616-656`) is owned by the engine (`Engine::sequence()`, `src/app/engine.hpp:589-592`)
and baked to parameter tracks on install (`setSequence`/`installSequence`, engine.hpp:615-618).

| Element | Type | In the Advanced strip? | Identity today | Notes |
|---|---|---|---|---|
| Ruler markers | `seq::Marker` (sequence.hpp:80) | yes, ruler row (Section and Cue; Beat as ticks) | none (time + name) | Beat markers are derived, never saved (sequence.cpp:2190-2195) |
| Sections | `song::SectionTimeline` | yes, one lane | index | singleton lane |
| Audio | `audio::AudioClip` list (engine) | yes, one lane | index | singleton lane, not sequence data |
| Shots | `seq::Shot` (sequence.hpp:332) | yes, one lane | name (not validated unique) + index | singleton lane |
| **Actors** | `seq::Actor` (sequence.hpp:409-445) | **yes, one lane each** | **`id`, unique (validate: sequence.cpp:935); not editable in the UI (inspector edits `node` only, sequence_panel.cpp:3774-3783)** | `node` names the composition node it drives (defaults to `id`) |
| Clip cues | `seq::ClipCue` (sequence.hpp:365) | yes, blocks in the actor lane | index in the actor's time-sorted list | not draggable in the strip; edited in the actor inspector (3843+) |
| Actor keys / path | `ActorKey`, `ActorPath` | no (inspector only) | index | |
| Overlays | `seq::OverlayCue` (src/seq/layers.hpp:65) | yes, one lane | `id` ("stable") | singleton lane |
| Sequence events | `seq::SequenceEvent` (src/seq/events.hpp:205) | **no** | `id` ("stable") | generated from sections; not drawn |
| Sequence / shot tracks | `params::Track` in `Sequence::tracks`, `Shot::tracks` | no | target + component | |
| **Parameter timeline** | `params::Timeline` (`timeline.tracks` in the project) | **no** (Advanced Timeline tab and Edit tab only) | target + component (also ND's generator's identity, `examples/neon-dreams/nd_project.py:10-15`) | camera/*, post/*, nodes/*, lights/* ... |

So the strip's lane identity can be a string key: `actor:<id>` for actors, `lane:sections|audio|shots|overlays` for the
singletons. Clip cues do not need ids for grouping or aggregation (both work per actor). A future
`param:<target>#<component>` key fits the same scheme if parameter tracks ever join the strip (owner question Q2).

**Neon Dreams, measured** (`23-full-film-ufo/project/neon-dreams.json`): 205 actors, 1,382 clip cues (45 distinct clip
names, e.g. Walking 358, Drums 270, ND_Watch 41), 100 markers, no shots, no overlays; 885 parameter tracks (176,376
keys: 405 nodes/*, 160 lights/*, 131 material/*, 88 particles/*, 55 clouds/*, 22 crowds/*, 16 fx/*, 5 camera/*, ...).
**116 of the 205 actors also move through parameter tracks** (`nodes/<n>/position|rotation`; the walkers), not through
actor keys: in ND an entity's animation is split between the strip (clips) and the parameter timeline (motion). That
matters for "Active at Playhead" (section 9, Phase 4).

## 3. Scene hierarchy APIs and the deterministic mapping (out of v1 scope, kept as a finding)

- Composition nodes: `scene::CompositionNode` (`src/scene/composition.hpp:306`), flat list `Composition::nodes()`
  (composition.hpp:1018) with `parent` by name (line 310); `setParent` refuses cycles (889), `wouldCycle` (1822);
  `kind: "group"` nodes exist for grouping.
- Crowd listening: `AnimationSpec::crowd` (composition.hpp:199), the scene's `animation.crowd` (ADR-2117), e.g. `ring3`.
- Crowd navigation groups (`scene.crowd.groups`, e.g. `aud_front`) spawn their own agents; they are not actors and
  have no actor to map to.
- Change signal: `Engine::revisions().scene` (engine.hpp:424) bumps on authored composition changes; the composition
  pointer changes on a reload.

Actor to scene: `Actor::nodeName()` -> `Composition::findNode`. Deterministic grouping key per actor, first that applies:
1. the node's parent chain (group nodes), root first;
2. else the node's `animation.crowd`;
3. else unassigned (stays in the actor's default place).
A node that does not exist (an actor whose node is gone) is "Unassociated", never dropped.

**What that gives Neon Dreams today**: no actor node has a parent (all 205 are roots; the 28 group nodes hold bobbing
props and UFO parts). 89 actors have a crowd (`band` 62, `ring1..5` 26, `band_drums` 1); 116 (the walkers and flyers)
have none. So "Scene Hierarchy" on ND today yields `band`, `ring1..5`, `band_drums` and 116 ungrouped actors. Useful,
not the spec's Characters/Aliens tree. Getting that needs either the scene authored with group nodes (ND's builder could
parent its cast under `cast_band`, `cast_walkers`, ...) or extra signals (asset file: 6 alien GLBs + astronaut; node
kind). Owner question Q4.

## 4. Serialization: where the metadata lives

Facts:
- Project top-level keys this build owns are listed in `kProjectKeys` (`src/app/engine_project.cpp:1449-1457`);
  **any other top-level key is kept verbatim** (`projectExtras_`, written back at 1432). So an older build keeps a new
  block untouched, and a legacy project without it loads as before.
- The `sequence` block's reader **drops unknown keys** (`Sequence::fromJson`, sequence.cpp:2239-2419 reads named keys
  only), and `Engine::hasSequence()` (engine.hpp:605-614) decides whether the block is saved at all from its content.
- Neon Dreams' generator regenerates `sequence` and keeps any top-level key it does not write (`nd_project.py:10-13`).
- Project blocks are versionless inside; the file has `format`/`version` (`kProjectFormatVersion = 4`,
  `src/params/serialization.hpp:30`, migrations keep unknown keys, line 66-68). A new optional block needs no format
  bump.
- Editor view state already has a home: the `editor` block (`editor.draft`, ADR-2203; writer engine_project.cpp:1308-1318,
  reader 2843-2860): per project, forgiving on read (a bad entry is a warning), not undoable.
- `<name>.views.json` is Neon Dreams' render-configuration file; the engine does not read it. Not a home for this.

Recommendation:
- **Organization (undoable, project data):** new top-level block `timelineGroups`, `{"version": 1, ...}` (schema in
  section 8), added to `kProjectKeys`, `kPatchableBlocks` (engine_project.cpp:3394-3396) and the captured blocks
  (`src/app/edit_capture.cpp:64-65`), plus `schemas/avgen-project.schema.json`. Absent = flat (today's behaviour).
- **View state (not undoable):** `editor.timeline` in the existing `editor` block: collapsed group ids, per-track height
  overrides. Density preset default: Studio settings (`AppSettings`, preferences folder), per-project override in
  `editor.timeline`. Search text, filters and selection are never saved.
- **Not in the scene file**: organization is not scene structure (spec 4.4), and the scene file is the generator's for
  ND (`nd_project.py:8-9`).

Legacy proof (Phase 1 test, written first): load every example project and the ND copy, save, and compare documents:
no `timelineGroups` key appears, `sequence` is byte-identical, and the strip draws the same lanes in the same order.

## 5. Undo/redo and transactions

- One history: `app::EditSystem` (ADR-092). The Sequence panel brackets a mutation with `beginEdit`/`commitEdit`,
  copying the **whole `seq::Sequence`** before and after (`sequence_panel.cpp:2413-2437`, `TimelineChange`,
  `src/ui/edit_history.hpp:123-129`). Undo calls `engine.setSequence`, i.e. **a full re-bake** (`src/ui/edit_history.cpp:199-212`).
- Session edits are measured, not described: `app::EditCapture` (`src/app/edit_capture.hpp:1-44`) compares before/after
  per domain; `sequence` by its JSON (edit_capture.cpp:254-261) and the listed project blocks as a
  `ProjectBlocksChange`, undone through `Engine::applyProjectBlocks` (engine.hpp:1184; edit_history.cpp:312-318) with
  no re-bake.
- The Edit tabs write through `DocumentEditor::patch` = `document.patch {document: "project"}` inside a
  `GestureTransaction`, one history entry per gesture, a `test` op guarding a stale read (ADR-2427/2428).
- The Advanced panel has no session client today, but the application owns one (`operatorClient_`,
  `src/app/application.hpp:781`) and already hands the panel `edits` and `jobs` (application.cpp:4414, 4496).

Recommendation: **every organization edit is one `document.patch {project}` replacing `/timelineGroups`**, guarded by
a `test` of the block's `revision` field, through `DocumentEditor` with the operator client passed to the panel. The
new value is computed by pure functions (`createGroup(org, ...) -> org`), so the model is TDD-able without a window and
the patch is one op. Result: one undo entry per gesture, no re-bake, no playback path touched, and agents (Claude, the
API) get the same capability for free. No dedicated tool in v1; add a semantic `timeline.*` tool only if agents need it
(Q8). Collapse/expand, density, search and filters write `editor.timeline` directly and never enter the history.

Two edits are **not** organization and stay sequence edits with a re-bake: group **hide/show** (writes `Actor::visible`,
which the bake turns into `nodes/<n>/visible` keys, sequence.cpp:1617-1651) and deleting tracks. Those change the film,
so they go through the existing sequence path and are labelled as such (Q6).

## 6. Selection and drag-and-drop today

- Selection is index-based: a primary `(Selection kind, index)` plus a `chosen_` vector for rubber-band
  multi-selection (`sequence_panel.hpp:89-104, 328-345`). Kinds: Shot, Actor, Overlay, Section, Clip (= an **audio**
  clip). Clicking a clip cue selects its actor (`sequence_panel.cpp:1595-1600`); clip cues are never selected alone.
- Header click selects the actor; a click on the dot toggles `visible` (1470-1484, not an undo entry). Rubber band over
  lanes selects actors whose lane it touches (2390-2397). Shift adds. Delete/Backspace removes the selection (1642, 1702).
- Drags (`enum class Drag`, `sequence_panel.hpp:236`): playhead, shot move/trim, overlay move/trim, section boundary,
  marquee. **No lane reordering and no drag-and-drop of rows exists**; actor order is the vector order.
- `clearSelection` on project switch (ADR-1390). An index selection goes stale if rows reorder; the group work moves
  actor selection to ids.

## 7. Profile of the current timeline

Two measurements, both on this branch's release build (7a3e5cda0), on a loaded machine (load average 20-30 from
other agents' builds), so medians are the numbers to read; p95 and max are noisy.

**A. Headless, the real panel.** A throwaway harness (scratch only) draws the real `ui::SequencePanel::draw` in a
1440x360 ImGui window on an offline `app::Engine`, 300-600 frames per case, pointer idle and hovering. Panel draw
CPU per frame (median of two runs), vertices it submits:

| Piece | Actors | Clip cues | panel.draw median | Vertices | `Sequence::toJson` |
|---|---:|---:|---:|---:|---:|
| empty | 0 | 0 | 0.01 ms | 2.1 k | 0.0 ms |
| small | 2 | 12 | 0.02 ms | 5.6 k | 0.1 ms |
| **Neon Dreams (real sequence)** | **205** | **1,382** | **0.28-0.37 ms** | **52 k** | 1.4-2.3 ms |
| synthetic | 100 | 2,000 | 0.34 ms | 65 k | 1.2-2.8 ms |
| synthetic | 500 | 1,000 | 0.33-0.36 ms | 65 k | 1.0 ms |
| **synthetic (spec target)** | **500** | **10,000** | **1.55-1.78 ms** | **286 k** | 6-20 ms |
| synthetic | 500 | 20,000 | 2.8-3.6 ms | 527 k | 16-19 ms |

**B. Studio, windowed** (inside the GPU lock; `avgen --project <copy> --workspace advanced --capture-ui ...
--capture-ui-panel Sequence --capture-ui-frame 700 --profile-csv`, frames 300-700; the capture arm is the only way to
bring the Sequence tab to the front without code, which matters: in the default layout the bottom dock opened on
Modulation and the strip was not drawn at all). Neon Dreams copy, the same with its actors removed, and the same with
500 actors / 10,250 clip cues on real animated nodes:

| Project | ui.build median | imgui.record median | Strip's share (delta to no actors) |
|---|---:|---:|---:|
| ND, no actors | 1.63 ms | 0.11 ms | baseline |
| **ND (205 actors, 1,382 cues)** | **1.90 ms** | **0.22 ms** | **+0.38 ms** |
| **ND + 500 actors / 10,250 cues** | **3.29 ms** | **1.11 ms** | **+2.66 ms** |

Zero allocations in `ui.build` at the median in all three (the profiler's own counter).

What it says:
- **Today's cost is linear in every lane and every cue, not in what is visible**: the panel shows about 9 actor lanes
  at the default layout (capture: review folder `118-timeline-hierarchy/01-phase0/strip-500-actors.png`), but draws all 500. At the spec's target the strip
  costs about 2.7 ms of CPU per frame (about 16% of a 60 fps frame) for 9 visible rows. Virtualizing the rows is the
  main performance win and is needed before groups add rows of their own.
- Neon Dreams today is cheap (about 0.4 ms); grouping must keep it there.
- Usability, not CPU, is the current blocker at ND scale: at 205 lanes the panel scrolls as a whole, the ruler scrolls
  away, and the inspector is under the last lane.
- **Aggregation is cheap enough to rebuild on change** (throwaway prototype, 500 tracks, 34 groups 5 deep, 2,048 bins):
  rebuild 0.07-0.26 ms for 10k-20k cues; drawing 100 collapsed lanes 1,200 px wide is 0.06-0.3 ms. No incremental
  scheme is needed; a revision-keyed cache is.
- Storing organization inside `sequence` would make every organization edit pay a sequence JSON comparison in the edit
  capture (6-20 ms at 10k cues) plus a re-bake on undo; a separate block pays for its own few KB.

Phase 5 (hardening) targets (proposed): at 500 tracks / 10k cues with 100 rows visible, strip CPU (ui.build + imgui.record delta)
at most 1.0 ms per frame expanded, at most 0.5 ms with groups collapsed; Neon Dreams and small projects within noise
of today; search refresh at most 2 ms per keystroke at 10k clip names; aggregation rebuild at most 1 ms.

Reproduce: the harness, scripts and CSVs are in the review folder (`118-timeline-hierarchy/01-phase0/profile/`); none of it is in the repository.

## 8. Smallest change that supports grouping without touching playback

The playback path (`Sequence::bake`, `animationAt`, the Director) never reads the new block, and the actors vector is
never reordered by organization. Grouping is a **presentation layer over the strip's actor lanes**.

```
"timelineGroups": {                                   project block, undoable (document.patch)
  "version": 1,
  "root":   [ {"group": "3f9a1c07"}, {"actor": "alien_pop_0013"} ],     ordered members of the top level
  "groups": { "3f9a1c07": { "name": "Characters", "color": "#6f8fb5",    color optional (Phase 4 draws it)
                            "children": [ {"group": "b21e44d0"}, {"actor": "alien_pop_0021"} ] }, ... }
}
"editor": { "timeline": { "collapsed": ["3f9a1c07"] } }                 view state, not undoable
```

- **A member is a typed track reference**: a one-key object, `{"<kind>": "<id>"}`. v1 kinds are `group` and `actor`.
  A kind this build does not know is kept verbatim and in place (round-trips, never drawn), so parameter tracks or
  any future lane kind can join without a format change.
- **Stable group ids**: random 8-hex ids minted on create, never reused; names are labels only.
- **Membership and order in one structure**: each container lists its children in order. A member appears at most
  once, every group is listed exactly once and reachable from the root, so there are no cycles and no double
  membership; `checkProjectBlock` refuses a patch that breaks this, and a load warns and repairs.
- **Unlisted tracks** (new actors, legacy projects) follow the listed members at the root, in sequence order. Existing
  projects and a new actor need no write.
- **Stale members** (an actor deleted) are kept and skipped when drawing, so undoing the delete puts the actor back in
  its group.
- **Deleting a group** moves its children into its parent at its position; no track or animation is touched.
- The singleton lanes (ruler, Sections, Audio, Shots, Overlays) stay pinned on top, outside the hierarchy.
- Flat view (spec 4.1 C) is a view toggle, not a mode in the block: it draws the actors in sequence order and ignores
  groups (Phase 4).
- **Runtime (ImGui-free):** a row model rebuilt only when its inputs change (the block's revision, a new
  `Engine::sequenceRevision()` counter bumped by install/clear, the collapsed set, the lane height): a flat vector of
  rows `{kind, key, depth, y, height}`. Drawing binary-searches the rows in the visible y range. Aggregation per group
  (Phase 2) is a time-binned count cached by the same revisions.

What a group in the owner's example is today: the strip's only multi-track kind is the actor, so "Vegetation", "Floating
Islands", "Key Lights" or "Atmospheric Effects" can hold tracks in v1 when those things are actors in the scene, i.e. a
sequence actor driving that node (any node can be an actor: a tree, an island, a light rig; `Add Actor` lists every
composition node). Lights and effects animated through parameter tracks (`lights/*`, `fx/*`) are not strip lanes yet;
when they become lanes they join groups as a new member kind (`{"param": "<target>#<component>"}`) with no format change.

## 9. Phased plan

Rules for every phase (owner): user friendly means working behaviour, **no tips or hint text**; every UI change has a
**real-input Studio E2E test proven failing on main first**; **no ADR numbers in UI text**; **no compat shims**; TDD
(unit tests before code); suites (CPU, render, Studio E2E) exit 0 before merge; owner approves visuals before merge.

E2E fixture: the E2E project is the Audio Response Lab copy (docs/testing.md "Studio E2E"), which has no actors. Each
timeline E2E test adds its actors with `callTool("document.patch", ...)` on `/sequence/actors` (actors need no
existing node to validate), e.g. 300 actors, so no commercial asset is involved. Strip geometry comes from `stripRect()` and the panel's row
rectangles (`rowRects()`), the way the existing strip arms find their targets; the clicks and drags are real input.

### Phase 1: group foundation (about 2 ew)

- Files: new `src/seq/timeline_groups.{hpp,cpp}` (model, pure ops, JSON, validation; engine-side because the engine
  reads and checks the block), `src/ui/timeline_rows.{hpp,cpp}` (row model, drop targets);
  `src/app/engine_project.cpp` (block reader/writer/check; 3 tables), `src/app/edit_capture.cpp`, `src/app/engine.hpp`
  (`sequenceRevision`), schema; `sequence_panel.{hpp,cpp}` (header column draws rows; vertical
  scroll region for lanes with pinned ruler/fixed lanes); `src/ui/ui_logic.hpp` (`StripLanes` takes a row block).
- Tests first: unit `[timeline-org]`: create, nest, rename, delete empty, delete non-empty (children move to parent),
  reorder, move track in/out, refuse cycle and double membership, stable ids across rename, unlisted-actor placement,
  stale keys kept; JSON round trip; legacy projects (all examples + ND copy) load and save with no new key and
  identical `sequence`; undo/redo of each op through `document.patch` restores the block and leaves `sequence` JSON
  and the baked timeline byte-identical; playback identity (bake with and without groups).
- E2E (fail on main first): create group from selection; rename by double-click; drag a track onto a group; drag
  between groups to reorder; drag a group into its own child is refused; collapse/expand; Cmd+Z/Cmd+Shift+Z each;
  save, reopen, organization and collapsed state back.
- Risks: header column becoming real ImGui items inside the hand-drawn strip (hover/ActiveId fights, ADR-103 class);
  index-based selection going stale (move to ids); the vertical scroll region changes the strip arm's coordinates.

**Phase 1 as built (ADR-2900, ADR-2901).** As planned, with these differences: the unit tag is `[timeline-groups]`
(plus `[timeline-rows]`, `[adr2901]`); group header rows are one lane high, so the row arithmetic stays uniform
(`StripLanes::rowTop/rowAt/rowSlotAt/visibleRows`); the overlay lane moved above the track viewport with the other fixed
lanes; a top-level drop among unlisted actors first lists them (`seq::listUnlisted`) so the slot means the row pointed
at; with no Session (a headless run) the panel applies the block through the same `EditCapture` record. Menu items
(sentence case, as the panel's other menus): New group / New group inside, Group selected tracks, Move out of group,
Rename..., Collapse/Expand, Delete group. Selection: click, Cmd+click (add/remove), or a band across actor lanes.
E2E category `timeline` (5 tests). Not in Phase 1: group colour editing (a set colour is drawn), keyboard row moves.

### Phase 2: collapsed overview lanes (about 1 ew)

- Files: `src/ui/timeline/activity.{hpp,cpp}` (bins, pyramid, cache), panel drawing and tooltip.
- Tests first: aggregate of overlapping tracks, nested groups, empty group, update after cue move/resize/insert,
  membership change, descendant change, cache not rebuilt on an unchanged frame (counter), 10k-clip build time budget.
- E2E: collapse a group, the lane shows activity where its actors have clips and none where they do not (pixel probe
  on the capture); hover shows the count; click on activity expands and seeks.
- Risks: defining activity for actors whose motion is in parameter tracks (ND walkers); v1 uses clip spans plus actor
  path/key spans, parameter tracks only if Q2 says so.

**Phase 2 as built (ADR-2970).** As planned: `GroupActivity` in `src/ui/timeline/activity.{hpp,cpp}` (now `seq::GroupActivity` in `src/seq/timeline_activity.*`, ADR-2971), unit tag
`[timeline-activity]`. Activity is clip spans, path and key spans, and **parameter-track motion on the actor's node**
(`nodes/<node>/...`, from a key to the next differing one; disabled and beat-timed tracks not counted): the owner
decided Q2 this way on 2026-12-18, for Neon Dreams' walkers. Bins are a power of two, about eight a second (64 to 4096); each actor's spans merge into bin
ranges so a track counts once per bin; per-group counts come from a difference array and a max pyramid answers any
pixel column exactly. All groups build at once, keyed by the sequence, groups and project revisions (the parameter
timeline has none of its own; every authored edit bumps the project's), the cast's count and end ids and the piece's
length, and only while some group is folded. The bars are as tall and as bright as the count is of
the group's busiest moment. Hover shows "N of M tracks active"; a press on activity unfolds and seeks; a press where
there is none is empty lane space, as before. The strip's `StripRect` now carries the view's start and span for tests.
E2E (category `timeline`): `folded-group-shows-activity` (pixel probe plus a no-rebuild check over idle frames),
`folded-group-hover-count`, `folded-group-click-opens-and-seeks`.

**Agent access as built (ADR-2971..2973), between Phases 2 and 3.** Agents reach the groups through eight `timeline.*`
tools (`src/api/timeline_tools.cpp`):
- `list_groups` and `group_activity`, which are reads and safe live;
- `create_group`, `move`, `rename_group`, `delete_group` and `organise`, each one undo entry and paused live;
- `fold`, which is view state and safe live.

The orchestrator and the engine agent get all eight. The art agent gets the two reads: it makes no tracks.

Each group records who arranged it (`arrangedBy: agent`; absent means the owner's; no version bump). Every write is
stamped by its caller's role, and an agent's edit that would change an owner's group is refused. The one exception is
a new or top-level track added at the end. Agents organise by default: the prompts and the scene-authoring skill say
so, and `timeline.organise {auto}` names groups from track ids ("alien_pop_0013" goes to "Alien pop"; shared first
words nest; a lone track stays put).

The assistant's history sink splits the request's group edits into their own entry, "Organised the timeline". Before
that, it groups any new track the request left ungrouped. Create's Undo Iteration takes both entries. Unit tag
`[timeline-tools]`; E2E `timeline.agent-groups-tracks`, `timeline.agent-organises-new-tracks` and
`timeline.agent-leaves-owner-group` (the fake Claude's `onMessage` turns).

Not done: parameter tracks and routes are not strip rows yet, so only sequence actors can be grouped.

### Phase 3: search and filtering (about 1.5 ew)

- Files: `src/ui/timeline/track_filter.{hpp,cpp}` (index of track names, node names, group names, clip names; filters),
  the search row above the header column.
- Tests first: by actor id, node name, group name, clip name (`ND_Watch`); combined filters; Active at Playhead per
  lane kind; Has Clips in Range; Selected only; clearing restores the saved collapsed set exactly; renamed/deleted
  entities; index rebuilt only on revision change.
- E2E: type `alien_pop_0013` and only that row (and its ancestors) remain; type a clip name; toggle Active at Playhead
  while playing; clear restores.
- Risks: "Active at Playhead" for ND walkers (motion in parameter tracks); keep search state out of the project file.

**Phase 3 as built (ADR-3000, ADR-3001).** The index and filter are in `src/seq/timeline_filter.{hpp,cpp}`, not
`src/ui/timeline/`, so the agent tool can share them. Unit tag `[timeline-filter]`.

A **Find** row above the strip has a text field (every word must match the id, node, group names or clip names, case
ignored) and three toggles: Active now, Clips in view and Selected. While a search is on, the row also shows Clear and
"n of m tracks". The rows are the kept tracks and their groups, all open. The folded set is untouched, so Clear
restores the rows exactly. The search is view state, never saved.

The index is keyed on the sequence, groups and project revisions. What the filter keeps is measured each frame; rows
are rebuilt only when that changes.

Agents get `timeline.find_tracks` (read, safe live), and `timeline.organise` plan groups take `match`.

E2E tests: `timeline.find-track-by-id`, `timeline.find-track-by-clip` and `timeline.find-active-while-playing`.

### Phase 4: density and visual refinement (about 1.5 ew)

- Compact / Normal / Expanded (22 / 32 / 48 pt before UI scale), per-track override, group colours with inherited
  accents, clip label ladder (short name, name, name + speed), context menus (spec 7.3), expand/collapse all, reveal
  selected, a key for toggling the selected group (bound in the command table first, `src/ui/shortcuts.hpp` rule).
- Tests first: row heights per preset, labels never overlap a neighbour (pure layout), colour inheritance.
- E2E: switch density and the row count visible in a fixed panel height grows; context-menu actions each.

**Phase 4 as built (ADR-3010..3013).** Densities are 22 / 32 / 48 points for track rows; a group header stays at most
26 (`kGroupHeaderMax`). The density comes from a track's own (its menu: Track height), else the project's (the Height
menu on the Find row, `editor.timeline.density`), else the Studio setting (Settings > General, owner decision 7). All
of it is view state, saved with the project and never an undo entry. `StripLanes` takes per-row offsets; the panel
rebuilds them only when the rows, heights or zoom change, and an E2E checks an idle frame rebuilds none. Colours are
inherited (`seq::styleRows`), a shade lighter per level, from an eight-colour muted palette. Lock (`"locked": true`)
protects a group's tracks in the strip only: no drag in or out, no visibility click, no clip edits, inspector disabled.
Hide tracks / Show tracks is one sequence edit that names itself (decision 6); there is no solo. Menus gained New group
beside, Select tracks, Colour, Lock, Move to group, Track height and Reveal containing group. Flat, Expand all and
Collapse all sit on the Find row. Cmd+Shift+F (`timeline.toggle_group`, bound in the command table) folds the picked
group or the selected track's group. Clear and the palette's Reveal Selected Track open the selected track's groups and
scroll to it. Agents got `timeline.color_group` and `color` on create and organise; organising colours the top-level
groups it makes apart, and nested ones inherit. Lock is not enforced on agents' animation edits (an open question). E2E:
`timeline.density-shows-more-rows`, `timeline.group-colour-and-lock`, `timeline.group-menu-actions`,
`timeline.expand-collapse-flat-and-key`, `timeline.agent-colours-groups`.

### Phase 5: hardening (about 1 ew)

- Perf re-run of section 7's table with groups, search, overview lanes and all expanded; legacy and ND round trips;
  undo/redo sweep; playback regression (bake identical, frame hashes of a short `--range` render identical with and
  without groups); E2E regress set; docs (Handbook / Live Scene Guide timeline section) after owner approval.

**Phase 5 as built (ADR-3020).** Grouping is held to change nothing that plays: a project with nested, coloured and
locked groups, folds, a track height and the flat view bakes the same timeline and plays the same values and entity
transforms frame by frame (forward and by jumps) as the same project without them, and the two saved files differ only
in `timelineGroups` and `editor.timeline` (`test_timeline_hardening.cpp`). A two-second `--range` render of a Neon
Dreams copy with and without its groups gave 60 byte-identical frames. Neon Dreams round-trips with every actor
grouped (`[neon][generated]`). One undo/redo sweep walks every group edit, the person's and an agent's request with
its organising pass, back and forth through identical snapshots. Budgets at 500 tracks, 10k cues and 36 groups
(`test_timeline_budget.cpp`, `[needs-lock]`, best of seven): rows plus offsets 0.08 ms (budget 1 ms), search index
0.7 ms (5 ms), slowest Find keystroke 0.09 ms (2 ms). Section 7's windowed table again: the strip's share of
`ui.build` over a cast-less Neon Dreams is about 0.1 ms for Neon Dreams and for 500 actors, every layout (it was 0.38
and 2.66 ms in Phase 0), with no allocation. No new agent tool; the Handbook and Live Scene Guide wait for the
owner's approval of the visuals.

**Phase 6 as built (ADR-3050..3052): parameter tracks and routes as rows.** Owner decision 2026-12-18, which reverses
decision 2 below. A parameter animation track is a row keyed by its target (`#c` for one component). An authored
modulation route is a row keyed `source>target` (`~2` for repeats). Tracks a sequence bakes from its actors stay with
their actor and get no row, and routes a graph, entity or macro made get none either. Ungrouped ones sit in folded
"Parameters" and "Routes" sections under the tree. A click opens a section, and the open state is saved in
`editor.timeline.open`. Collapse all folds the sections too. In groups, parameter tracks and routes behave like actors:
drag, menu, lock, colour, Find, and overview lanes. The rows draw their keys and segments, or a route's bar and amount.
The pure model is in `seq/timeline_items.*`, the engine read in `app/timeline_items.hpp`, and the unit tag is
`[timeline-items]`.

The organising pass groups new parameter tracks under a folded "Parameters" group by part of the scene (nested by
second segment past 12 tracks), and new routes under a folded "Routes" group by signal family (ADR-3051). It does not
fill the person's same-named actor groups.

The tools take `params` and `routes`. `timeline.find_tracks` returns each match's `kind`, and `timeline.list_groups`
counts `ungroupedParams` and `ungroupedRoutes`. There is no new tool, and the art agent stays read-only.

Budget at 1,000 parameter tracks and 200 routes (`[needs-lock]`): rows and offsets 0.27 ms, search index 1.7 ms,
slowest keystroke 0.35 ms, folded lanes 1.6 ms. Windowed Neon Dreams copy (885 parameter tracks less the actors' baked ones, and 121 routes),
median `ui.build` over 400 frames, Phase 5 rebuilt on the same main:

| Case | Phase 5 | Phase 6 |
|---|---|---|
| Neon Dreams, sections folded | 1.576 ms | 1.635 ms |
| Neon Dreams, both sections open | (no sections) | 1.579 ms |
| Neon Dreams, with groups | 1.612 ms | 1.658 ms |
| Neon Dreams without actors (all 885 tracks are rows) | 1.559 ms | 1.622 ms |

So the rows cost about 0.05 ms a frame, with no allocation. Neon Dreams round-trips with every parameter track and route grouped, and the saved file changes only in
`timelineGroups` and `editor.timeline`.

E2E `timeline.params-and-routes-as-rows` and `timeline.agent-organises-params-and-routes` both failed first against a
build without the panel's items and the pass's item plan. The existing timeline E2E tests now read only actor and group
rows, because the fixture's 67 routes add a Routes section.

Total about 7 engineer-weeks (Phase 1 2, Phase 2 1, Phase 3 1.5, Phase 4 1.5, Phase 5 1), phases mergeable one at a
time. Phase 4 also adds the Flat view toggle.

## 10. Owner decisions

Decided 2026-12-17: the recommendations for 1, 2, 6, 7, 8 and 9 are approved; 3, 4 and 5 are dropped with the scene
hierarchy (all groups are manual). The questions as asked:

1. **Where is group organization saved?** Options: a new top-level project block (`timelineGroups`), inside the
   `sequence` block, or a per-user file in the preferences folder. **Recommend the project block**: it travels with the
   project, older builds keep it verbatim, Neon Dreams' regeneration keeps it, and undo does not re-bake.
2. **Which tracks can be grouped in v1?** The strip only has actor lanes as a multi-track kind; Lighting and Cameras in
   the spec's example are parameter tracks (ND: 160 lights/*, 5 camera/*) that the strip does not show today.
   **Recommend v1 = actor lanes only** (key scheme already admits parameter tracks), and a separate decision later on
   whether the strip should show parameter tracks at all (that is a bigger change: 885 tracks in ND).
3. **Hybrid organization in v1?** **Recommend no**: three independent modes, plus "Copy scene grouping into custom
   groups" (one undo step) to start a custom tree from the scene's.
4. **What counts as "scene hierarchy" for actors?** ND's actor nodes have no parents; only 89 of 205 carry a crowd.
   **Recommend parent chain, then `animation.crowd`, then ungrouped** (deterministic, no guessing), and, separately, have
   ND's builder parent its cast under group nodes so ND gets a real tree. Asset-file grouping (6 alien GLBs) only if
   you want it as a fallback.
5. **Is Scene Hierarchy the default mode?** **Recommend Flat stays the default for every project, new or old**; the
   mode is saved per project once chosen. (Scene mode on ND today mostly shows crowds, which would surprise.)
6. **Group mute/hide, solo and lock.** The only per-actor state the film reads is `Actor::visible` (hides the node).
   **Recommend: group "hide/show" sets `visible` on the children as one sequence edit (it changes the film, and says
   so in its undo label); lock is view-and-edit protection in the strip, saved in the organization block; no solo in
   v1** (there is no engine meaning for it that does not change playback).
7. **Expanded/collapsed state: per project or per user?** **Recommend per project in the `editor` block** (like the
   Draft view), so it reopens as left. Density default in Studio settings, per-project override.
8. **Engine API surface.** **Recommend `document.patch {project}` on `/timelineGroups` in v1** (what the Edit tabs
   use; agents can organize too), and no dedicated `timeline.*` tool unless agents need semantic operations later.
9. **Layout of the strip with hundreds of lanes.** Today the whole panel scrolls, so the ruler scrolls off and the
   actor inspector sits under the last lane. **Recommend in Phase 1: ruler and fixed lanes pinned, the track rows in
   their own vertical scroll region, inspector unchanged below.** This is a visible change to an existing panel.
