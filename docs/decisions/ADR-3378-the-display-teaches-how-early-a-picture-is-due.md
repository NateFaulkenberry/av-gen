# ADR-3378: The display teaches how early a picture is due

- Status: Accepted (fix/show-pacing-phase). Extends ADR-1609; `--live-vsync-align off` still turns the alignment off.
- Code: `src/app/present_limit.hpp` (the learning), `Application::learnPresentLimit` (what it is told),
  `gpu::FrameTimeline::takeFinished` (each frame's GPU time), `platform::PresentTimes::take` (each picture's number and time).
- Tests: `tests/unit/test_present_limit.cpp` (`[adr3378]`).

## Problem

ADR-1609 puts a frame's GPU end 2 ms before a refresh. In a window on the desktop the picture is due earlier than that:
measured from outside on a real 30 fps scene, 77 to 82% of the pictures were up for their two refreshes with the alignment
on, 95 to 99% with it off. Fitting the frames' GPU times to what was seen puts the limit at about 9 ms before the
refresh, and 11 ms more room gave 99.7 and 99.0%.

A fixed 11 ms is not the answer. The limit belongs to the compositor and is not the same for a window, a full-screen window
and another display. In a model with the same GPU times and a limit of 2 ms, 11 ms more room is no better than none:
the quick frames then make the refresh before their own.

## Decision

- Both ends are measured: when the GPU finished a frame, and when the display showed its picture (ADR-3364). A picture
  finished `x` ms before a refresh and shown at the next one proves the limit is more than `x`. One shown `y` ms after it
  was finished proves it is at most `y`. The limit is the value the recent pictures contradict least; of equals, the smallest.
- A frame's GPU end is its hand-over to the GPU plus its own GPU time, the sum the lead is made of. The GPU's timestamps
  are not used as times of day: measured, their zero was 10.3 s from the host clock's and moved by 2.6 s within a run.
- It rises only on late pictures, five at least. A picture that went up right after the one before it may have waited for
  that one, and is not counted; so at one picture every refresh nothing is learned and the pace stays ADR-1609's.
- The lead becomes ADR-1609's plus the limit plus 1 ms. The phase still moves by at most 0.5 ms a frame.
- Another window, display, refresh rate, or going in or out of full screen starts again from nothing.
- Without display times nothing is learned and the lead is ADR-1609's.
- `--live-vsync-align <ms>` is a fixed room in place of the learned one; `0` is the pace before this decision.

## Consequences

- The first seconds in a new window are paced as before, until enough pictures have been late.
- Where the limit is short, a picture is shown up to about 2 ms later than before; where it is long, earlier.
- The quality levels and Auto's decisions read the frame interval and the GPU time, and neither is changed.
