# ADR-2281: "What changed" is grouped from the transaction's affected block [NEEDS API LEVEL 3]

- Status: Accepted (2026-11-27), ui/114-create, top commit (Studio UI overhaul, Phase B, A2; plan section 5.2,
  A2 report section 4.5). Inert until API level 3 merges and the control plane keeps `affected` (U-8).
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
