# ADR-3363: One slow frame does not make the projection skip pictures

- Status: Accepted (fix/show-pacing).
- Amends ADR-1089 (`PresentPacer`): when an output starts and stops being shown fewer pictures. What it protects against,
  an output whose every acquire blocks the loop, is unchanged.
- Code: `src/app/output_manager.hpp`. Tests: `tests/unit/test_projection.cpp` (`[adr3363]`).

## Problem

One acquire over 4 ms halved the pictures an output was shown, a second one halved them again, and each step back took 8
presents, counted at the reduced rate. A real show, measured from outside, has exactly 8 gaps of about 133 ms followed by
8 of about 67 ms some seconds after its projection opened: the projection at every 4th and then every 2nd picture for
1.6 s, while the loop ran at its target.

## Decision

- A step down takes three slow acquires in a row (`kSlowInARow`), or one of 100 ms or more (`kStuckAcquireMs`).
- A step back takes two fast presents, not eight. An output that is slow again within 60 presents of a step back has to
  stay fast for twice as long before the next one (up to 16), so a window that is fast only because it is asked less
  often is not probed over and over.

## Consequences

- An output that is slow every time costs the loop a few more blocked acquires before it is paced (9 instead of 3), then
  one in eight frames as before.
- The threshold and the constants come from one recording and the older measurements, not from a sweep.
