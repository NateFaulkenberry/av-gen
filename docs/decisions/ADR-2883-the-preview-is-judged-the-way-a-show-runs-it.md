# ADR-2883: the preview's cost is judged the way a show runs it

Status: accepted (2026-12-17), eng/engine-followups-1217

Builds on ADR-2424 (the 0.2 ms budget) and ADR-2501 (asserted on a quiet machine).

## Context

`the preview costs 0.2 ms or less per refresh` failed on most gates on a quiet machine, at 0.24 to 0.35 ms. What it did: 600
refreshes of a 1920x1080 target, a 4 ms sleep between them, the pass timed, and a median of `cpuMs` plus the last collected GPU
time. Three things made that number unsound:

1. **The GPU sat idle between refreshes.** An idle GPU drops its clocks within milliseconds, and a submit and a pass after a gap
   cost several times what they cost with the GPU busy. Measured with one probe on this machine (medians, `cpu` / `gpu`, ms):
   after a 4 ms gap 0.06 / 0.07, after 16 ms 0.14 / 0.60, after 33 ms (the show's refresh interval) 0.18 / 1.6; with the show's
   own frames on the queue between refreshes 0.11 to 0.15 / 0.02 to 0.12. A show never has an idle GPU between refreshes.
2. **The sum includes a quantity the show never pays.** The runtime latch adds the pass's GPU time only when the pass is timed,
   which is a measuring run (ADR-2424 5). In a show the latch reads the CPU time alone.
3. **The pass's own time is not stable at 0.2 ms.** With the GPU busy, the median of the same pass was 0.025 to 0.23 ms across
   runs (the clocks), so 0.2 ms is inside its noise.

## Decision

The budget stays 0.2 ms and the latch is unchanged. The test now measures what the budget is about:

- the show's frames (four full 1080p draws, repeated for 16 ms) are on the queue between refreshes;
- the asserted number is the CPU time of a refresh with **no GPU timing**, as in a show, median over 300 refreshes after 60
  warm-up ones, held to 0.2 ms (measured on a quiet machine: 0.04 to 0.09 ms, p99 under 0.21);
- the timed pass is measured in a second run and printed with the sum; its median is held to a ceiling of 0.5 ms (about twice
  the slowest median seen), which catches a pass that became a different cost without asserting a number its clocks decide;
- the quiet-machine rule of ADR-2501 stays: asserted below half the core count of load, printed and warned otherwise.

## Consequences

The test passes reliably on a quiet machine and still fails if the preview's CPU cost, its pass or its submit gets more
expensive. The Perform caption's cost line (CPU plus GPU, in a measuring run) is unchanged and is still printed by the test.
