# ADR-2501: the preview budget is asserted on a quiet machine

Status: accepted

## Context

`the preview costs 0.2 ms or less per refresh` failed at 0.358 ms and 0.40 ms on two branches while the machine load average was about 11, and passed alone. The measured quantity is `PerformPreview::Result::cpuMs`, the wall-clock time (`steady_clock`) of encode, finish and submit, plus the GPU pass time. Wall-clock time includes every moment the encoding thread is runnable but has no core. With load above the core count the test measures the scheduler, not the preview. Warm-up (30 refreshes) and sample count (600, median) were already adequate: the median is not what moved, the whole distribution shifted.

## Decision

The budget stays 0.2 ms, and the runtime latch (`PreviewBudget`) is unchanged: in the show the latch reads the same wall-clock number and a loaded machine should latch the preview off. The test is what changes. It always prints the cost lines, and asserts the median budget only when the one-minute load average, read before and after the run, is below half the core count. Below the core count is not enough: both failures came at a load of about 11 on a 12-core machine. Otherwise it emits a `WARN` with the load and the median and does not assert. The `g.samples > 100` check (the timing really ran) is unconditional.

This follows the quiet-machine rule of the CPU gate (`tools/gate/cpu-throttle.sh`, c130ace29), applied inside the test because a lone GPU test run does not pass through that gate.

## Consequences

A run on a busy machine no longer fails on a number it cannot trust, and it says so in its output. A real regression is still caught on any quiet run, including the gate's holds. Thread CPU time was rejected as the measure: it would hide the contention the runtime latch is meant to react to, and the test would then no longer agree with the latch.
