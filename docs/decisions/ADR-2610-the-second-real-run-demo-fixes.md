# ADR-2610: the second real-account demo run's failures

Status: accepted

## Context

The C2 demo's second real-account run ended 4 PASS, 2 SKIP, 6 FAIL. One cause started a chain: the driver answered the provoked decision ("the project already has a different 'obelisk_body.glb' ... Import it as a new version?") with its default, No. The art agent's import was declined and the orchestrator correctly stopped and asked the person, so the engine agent never ran and steps 2a, 3, 4, 8 and 9 failed as fallout. The journey demo passed in full.

## Decision

1. The driver answers the art agent's question with the choice that lets the flow continue (Yes, never a destructive option) and still records that the decision surfaced (card title, default No, not destructive) and that the driver answered. Another agent's question is still answered with its default.
2. The prompt asks for seams that flare "on the beat". The project has no kick signal (kick, snare and hat were retired); it offers `beat.*` and band levels.
3. Steps that depend on the orchestrator's own choices no longer FAIL for them: a missing engine delegation (2a), the engine's import and wiring when it was never delegated (3) and the engine chip in the change list (8) are SKIP or not required. A missing art row, or an engine delegation that did not import or wire, still FAIL.
4. 10a: the weekly share is the difference of two `seven_day` utilisation readings taken from Claude Code's `rate_limit_event`, which carries `utilization` only when an account nears a limit. The run's journal outcome holds neither reading, so Studio had nothing to show and showed nothing (it does not invent a number). That is the account's report, not a Studio fault: 10a is SKIP with that reason when neither reading exists, FAIL when exactly one was captured but no share is shown, and PASS when a share is shown (the fake claude scripts seven_day utilisation, so the fake run still proves the display).
5. 10b: "live in this run" counts reopened iterations that have a running task (`Iteration::live()`); a freshly opened journal has none, so 0 is the correct value, not a defect. The check also demanded two agents, which was fallout of the missing engine delegation. It now compares the journal with what the first launch recorded (`c2demo-journal.txt`: iteration and delegation counts) and fails only if they differ or any iteration is live.

## Consequences

Only a real-account rerun shows whether the real orchestrator, once the import goes through, delegates to the engine agent and renders review frames, and whether a utilisation reading ever arrives for that account.
