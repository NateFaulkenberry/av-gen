# ADR-3367: An empty band says nothing about the rows below it

- Status: Proposed
- Amends: ADR-3274 (passes are cut by time)
- Code: `src/gpu/slice_plan.{hpp,cpp}` (`BandWalk`, `RowCost`), `src/gpu/work_slicer.{hpp,cpp}`
- Tests: `tests/unit/test_slice_plan.cpp`, the two `[adr3367]` cases

## Context

A pass drawn in bands stops waiting when the rows left look cheap: when four times the last band's cost a row, over all
of them, fits one piece. Where the last band was empty sky its rows cost nothing, four times nothing is nothing, and
everything below goes out as one piece that nobody waits for.

The unit test shows it with 600 ms of work under a free 42% of the picture. Before this decision one piece held all 600 ms,
at every size tried from 360 to 4320 rows. The pass was then learned as costing almost nothing, so the next frame would
not have been cut either. A pass whose dearest row was already known did the same.

This was found while reading the code after macOS restarted the GPU during a render of a volume scene with empty sky above
its storms. **The gap is proved in the test. Its link to that restart is not.** Two things do not fit:

- macOS gave the reason as "CDM Kill timeout". CDM is, as far as we know, the GPU's compute side; the piece that was
  lost held render work.
- The piece was given up 96 ms after it was submitted. ADR-3274 has pieces of this kind stopped from about 400 ms.
  96 ms is not unusual for a volume march, though: two later pieces of one, in a test render with sixteen times a scene's
  steps, were discarded after 107 and 77 ms. ADR-2710 has the cloud march stopped as a hang at 70 to 220 ms.

The render was not repeated, on purpose.

## Decision

1. **A pass nobody has measured** sends at most a sixteenth of itself (or 64 rows, if that is more) without waiting. That
   was already the limit for each of its waited bands.
2. **A pass whose dearest row is known** counts the rows left at that cost or at four times the last band's, whichever
   is more, and no band grows past what that row would make too long. This does not apply where most of a band is the
   same whatever its rows: the dearest row was then measured with the vertex work in it.
3. **`RowCost::Even`** marks the passes where every pixel does a few reads: tonemap, linear depth, the volume's composite,
   the temporal capture, and the post stages except depth of field and motion blur. One band still speaks for the rest
   there. Everything else is `Uneven`, the default.

## Cost

Counted in the unit test with simulated costs, for a plain 1080p frame of ten passes, none over 9 ms:

| Waited pieces | Before | After |
|---|---|---|
| First frame | 20 | 81 |
| Every later frame | 0 | 0 |

ADR-3274 puts a further band at 2 to 3 ms in a render and a wait at about 11 ms in the live window. By that, the 61 extra
pieces are about 0.15 s once per render and 0.7 s once per session in the window. A pass first seen later in a session, an
effect switched on for one, pays its own share then: up to 17 waits. These times are worked out, not measured.

Measured since, without a window: the live loop at 1280x720, High, warm pipeline cache, five runs each in turn, medians.

| First frame | Waits before | Waits after | Before | After |
|---|---|---|---|---|
| Event Horizon | 30 | 92 | 103 ms | 162 ms |
| Glowmere Valley 2 | 36 | 117 | 410 ms | 497 ms |

No later frame waited, and the frames settled as soon as before. That is about 1 ms for each extra wait; in the window it
may be more, and was not measured there.

**Considered and not taken:** waiting once for every four pieces of a pass measured for the first time, which would bring the
waits to about a third. Up to four pieces would then be queued before a heavy pass is noticed, which works against what the
pieces are for. Under a tenth of a second, once at the start of a show, is the better price.

With the same 600 ms under a free sky, the longest piece is now under 170 ms at 540 rows and up, and under 200 ms at 360,
where 64 rows are the smallest step.

## Not changed

- The 32-row step, the time limits, and what a band draws: the picture is meant to stay the same byte for byte.
- Compute passes are not cut.

## Known gap

A pass learned as cheap whose cost jumps in one frame was still drawn whole that once (ADR-3274's known limit). An edit to
the scene can do that: more volume steps, a camera moved into a fog, a cut to a heavier view. The two pieces above came
straight after such a jump: the frame before took a quarter of the steps. That this is why they were lost is likely and
not proved. ADR-3386 is the guard, and says what it leaves open.
