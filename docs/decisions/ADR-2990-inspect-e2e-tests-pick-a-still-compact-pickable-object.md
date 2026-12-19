# ADR-2990: the Inspect E2E tests choose a still, compact, pickable object, and can run on another project

Status: accepted (2026-12-19), eng/nd-inspect-tests

## Context

Six Inspect E2E tests failed on a copy of the Neon Dreams project and passed on the usual fixture. Besides the blank
frames (a GPU hang on the project's first frames, fixed in ADR-3060..3064), four of them were test-fit problems that the
fixture could not show:

- The note tests picked the object furthest from the camera. In Neon Dreams that was a moving alien, so the anchor
  landed 502 m, then 1969 m, from the node's bounds read later.
- A scattered distribution ("kiosk") has its bounds centre in empty air, so a click at the centre selects nothing.
- The film-fade test counted the project's 229 light glyphs as picture, and a project's film grain lifts a black frame
  to about 1% (0.011 here), above the fixed 0.002 threshold.

## Decision

1. `pickFramableRow` waits 40 frames and keeps only objects that moved by at most a tenth of their radius, then takes
   the smaller half by radius, then the furthest. The choice is by property, not by name. No assertion is weakened.
2. The clean-view test clicks at a point where the viewport's own pick (the identifier target) answers with the object
   (`Driver::pickablePointOf`, nearest the centre).
3. The film-fade test takes its pictures in the clean view, and calls the film black when its mean is at most 0.002 or at
   most a tenth of the free viewpoint's.
4. `tools/studio-e2e/run.sh` takes `AVGEN_E2E_PROJECT=<project folder or .json>`: the project group runs on a
   disposable copy of that project instead of the Audio Response Lab fixture. The original is only read.
