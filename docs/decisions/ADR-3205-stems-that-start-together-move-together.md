# ADR-3205: Stems that start together move together, and an unsure offset is not offered

- Status: Accepted (fix/stem-offsets)
- Extends: ADR-1632 (the stem-set check), ADR-2792 (repairs AV Gen can make).
- Code: `src/audio/stem_source.{hpp,cpp}` (`checkStemSet`, `StemSetCheck::offer`, `sharedOffer`), `src/app/engine.cpp`
  (`refreshStemMixDiagnostics`), `src/app/engine_project.cpp` (`projectFixes`, `applyProjectFixes`).
- Tests: `[stem-offsets]` in `tests/unit/test_stem_offsets.cpp` (made-up audio with known offsets) and the repair in
  `tests/unit/test_self_contained.cpp`.

## Problem

A song's stems started 1.89 s before its mix, as exports often do. The check searched half a second each way, stem by
stem. In a song with a beat there is always something to find in half a second: it said the drums belonged 0.439 s
earlier, with a correlation of 0.72, and offered a button that would have set that. Accepting it put the drums off the
beat with no further warning.

## Decision

**Search ten seconds each way.** Every lag of the whole song is scored through one FFT at a quarter of the probe's
rate, then the best places are read sample by sample on the loudest second of each of 48 equal stretches. A five-minute
song with six stems took about 0.2 s, against 0.1 s for the half-second search.

**Look for the set before its stems.** Stems of one export share one start. Added together they are searched for as one
signal: moved as they stand, or, when their offsets differ, all at one offset. What one stem leaves open (a loop, a held
note), another settles. A clear answer is one warning and one repair that moves every stem, a silent one too.

**Say when it is not sure.** A place is clear when it matches at 0.5 or better and beats every other place more than
60 ms away by 0.1. Without that, the warning says AV Gen is not sure, names the two best places, and offers nothing. The
place a stem has now wins unless another beats it by 0.02.

**A stem that disagrees with its set is a warning, not an answer.** The warning names where it fits; no button moves it,
and none moves the set until it is settled. A project with a single stem still gets a repair when the place is clear.

**Say when the set does not fit at all.** Added together, stems matched their own mix at 0.38 or better on four real
songs, the lower ones through heavy processing, and another song's at 0.03 or less in six pairs. Below 0.15 the set is
reported once: another song, another version, or a start further away.

**Do not blame a stem the mix has hidden.** A quiet stem, or one in a heavily processed mix, matches little on its own.
Inside a set that is information, not a warning. So is a stem within 60 ms of the others that matches below 0.8
even at its best: effects on a mix do that. One that matches better there is a warning.

**The stems must agree with their sum.** One stem out of place can pull the sum's best place a little, away from where the
others already are; the loudest one can pull it all the way. A shared move is offered only when moving them all explains
more of the mix than leaving them, and than moving any one of them alone.

Saved offsets are never changed by the check. A project whose offsets are right reads as before.

## Consequences

- One displaced stem among aligned ones used to have a repair. It now has the warning and the offset, and a person sets it.
- One of the four real songs, processed and built on two-bar loops, reads as unsure: its best place is two bars away and
  the right one a close second. That is the honest answer. Music that repeats exactly for its whole length
  will read as unsure too.
