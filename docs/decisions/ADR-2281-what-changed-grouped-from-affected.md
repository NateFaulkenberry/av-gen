# ADR-2281: "What changed" is grouped from the transaction's affected block [NEEDS API LEVEL 3]

- Status: Accepted (2026-11-27), ui/114-create, top commit (Studio UI overhaul, Phase B, A2; plan section 5.2,
  A2 report section 4.5). Live since Phase C1 (2026-12-06): U-8 landed, see the amendment below.
- Code: `ui/workspace/change_set_logic.{hpp,cpp}` (ImGui-free), `ui/workspace/create_workspace.cpp` (the card)
- Tests: `tests/unit/test_change_set_logic.cpp` (`[ui][create][changeset]`)

## Decision

The task card groups a transaction's `affected` block (ADR-2174 on eng/engine-api-api3) into Scene (nodes), Look
(parameters under their node or domain), Reactivity (routes, "source -> target"), Files (an overwritten file in the
warning colour) and Renders (jobs). The UI groups and counts; it computes no diff. The card reads the block from the
journal's outcome record (`transaction.affected`), where the outcome will copy it once `ai::TaskOutcome` keeps it;
until then the card shows the flat parameter list it has today.

## Revisit triggers

- U-8 lands: `outcomeFrom` copies `affected` and the job ids into the outcome record.
- Phase C1 (A3): a Scene row selects the node in Inspect; Phase E (A5): a Look row opens its editor.
- Before and after values (U-A2-6).

## Amendment (2026-12-06, Phase C1 "the change set is real", ui/114-c1-changeset)

- U-8 landed. `ToolRunner` keeps the committed transaction's whole `affected` block (parameters, nodes, routes, files and
  `jobs`) in `ai::TaskOutcome::affected`; `changedTargets` is still derived from it (the sorted parameter paths) and is
  now only the flat fallback. `outcomeFrom` copies the block into `JournalOutcome::affected`, the outcome record writes
  it as `transaction.affected`, and `parseOutcome` reads it back, so an iteration reopened from disk carries it. A
  record written before this change has no block and shows the flat list, labelled as recorded earlier.
- The card reads `JournalOutcome::affected` (not the raw record) and is on for every new iteration.
- Rows select. A Scene row for an added or changed node, and a Look row for the values under `nodes/<name>/...`, name
  that node (`ChangeRow::node`); a click calls the host's `revealNode`, which is Inspect's `revealNode`: it selects
  through the store's one selection (ADR-2364) and switches to Inspect. The `scene` domain, routes, files and jobs, and
  a node this change removed, name none. `resolveNodes` asks the live scene (`CreateWorkspace::nodeExists`) and marks a
  row whose node is gone ("added, now removed"); such a row is muted and never selects.
- Tests: `[ui][create][changeset][c1]` (test_change_set_logic.cpp), `[u8]` (test_workspace_journal.cpp,
  test_ai_control_plane.cpp), and the outcome record check in test_create_logic.cpp.
