# ADR-2693: the E2E report and its verdicts

Status: accepted

## Context

The owner asked for a readable report after every run, for evidence on every failure, and for known defects to stay
visible without blocking.

## Decision

- Each Studio process writes `report.json`. `avgen --e2e-merge <dir>` merges them into `report.md` and `report.json`.
  The report gives totals, failures first (test, screen, component, expected, actual, the failed step, reproduction
  steps, the FAIL- screenshot, the warn and error log lines), every test, screens covered, timings with budget
  outliers, and the interactive elements tested or untested with the reason.
- Verdicts: PASS, FAIL, SKIP, NOT RUN, EXPECTED FAIL, UNEXPECTED PASS. A test marked `knownDefect(<branch>)` that
  fails is EXPECTED FAIL and does not fail the run. One that passes is UNEXPECTED PASS and does, so the mark comes off
  when the fix lands rather than lingering.
- A failed test is photographed (`captures/FAIL-<id>.png`) on the next frame. A test may end with no popup open.
- Visual regression: named captures are compared with a LOCAL baseline store outside the repository
  (`~/Library/Caches/avgen-studio-e2e/baselines`, `AVGEN_E2E_BASELINES`). Per-channel tolerance 6, at most 0.4% of
  pixels; a DIFF- heatmap on a difference. Baselines change only with `run.sh visual --accept`, never automatically,
  and are never committed (they can show third-party assets).
- Two processes per run: Home (tests tagged `home`: startup, project workflows, Home regressions) and a disposable copy
  of the fixture project for everything else. Each has a scratch HOME, preferences, TMPDIR and the fake `claude`.
