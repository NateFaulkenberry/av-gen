# ADR-3363: One slow frame does not make the projection skip pictures

- Status: Accepted (fix/show-pacing).
- Amends ADR-1089 (`PresentPacer`): when an output starts and stops being shown fewer pictures. What it protects against,
  an output whose every acquire blocks the loop, is unchanged.
- Code: `src/app/output_manager.hpp`. Tests: `tests/unit/test_projection.cpp` (`[adr3363]`).

## Problem

One acquire over 4 ms halved the pictures an output was shown, a second one halved them again, and each step back took 8
presents, counted at the reduced rate. A real show, measured from outside, has exactly 8 gaps of about 133 ms followed by
8 of about 67 ms some seconds after its projection opened: the projection at every 4th and then every 2nd picture for
1.6 s, while the loop ran at its target. A second recording has it in mid-show:
12 gaps of 66 to 83 ms within 1.3 s after one heavy moment.

## Decision

- An output that kept up until now is stepped down after 30 slow presents without a fast one (`kSlowInARow`, a second of a
  30 fps show), or after two in a row that each blocked for 100 ms or more. One stall, however long, and a heavy passage
  shorter than that cost the pictures they delay and none on top.
- An output already stepped down, or stepped back within the last 60 presents, needs three (`kSlowAgain`).
- A step back takes two fast presents, not eight. One that is slow again within those 60 presents has to stay fast for
  twice as long before the next step back (up to 16), so a window that is fast only because it is asked less often is not
  probed over and over.

## Consequences

- An output that is slow every time costs the loop about 36 blocked acquires before it is fully paced (3 before), then
  one in eight frames as before.
- A heavy passage longer than a second in which no present is fast is still answered by skipping.
- The constants come from two recordings and the older measurements, not from a sweep. The waits themselves were not in the
  recordings; that they were slow acquires is read from the pattern of the gaps.
