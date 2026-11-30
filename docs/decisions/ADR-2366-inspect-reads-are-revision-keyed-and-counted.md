# ADR-2366: Inspect's reads are revision-keyed, and a test counts them

- Status: Accepted
- Date: 2026-11-30
- Programme: Studio UI overhaul (114), Phase D1 (plan section 8 rule 4; A3 section 4.6)

## Decision

`InspectModel` (`src/ui/inspect/inspect_model.*`, ImGui-free) makes every Session call Inspect makes, through the
operator's `SessionClient` and the revision-keyed `ReadCache`:

1. No Session read per frame. The only per-frame Session call in Studio stays the poller's `session.info`.
2. Structure (`scene.get_summary`, `lighting.list`) is refetched when `revisions.scene` moves or another project opens.
   Values (`scene.get_node`, `material.list`, `modulation.list`, `audio.list_stems`) when `revisions.project` moves,
   debounced 250 ms, and only for the subject being inspected or the surface being shown. A surface not drawn reads
   nothing; Inspect not being the workspace reads nothing (except Go to's finder while the palette asks).
3. Answers are parsed when they change (a new value, or a fresh one for other revisions), never every frame.
4. `render.probe` only on request; stem levels (`signal.list {query: "stem."}`) at 10 Hz only while Stems is shown.
5. Every tool Inspect names is a read.

`tests/unit/test_inspect_model.cpp` drives the model frame by frame against a real operator session on a real project
(a group of 60 nodes and a root), and asserts from `SessionClient::lastFrame().callsPerTool`: a hundred steady frames
make no call but `session.info`; outline scrolling and searching make none; a value edit by another client refetches
`scene.get_node` once and the summary never; a structural edit refetches the summary once; every tool called is a read.
