# ADR-3396: The chord is found in the notes held

Status: accepted; amended by ADR-3421 (what it finds are signals of every project)

## Decision

`sonic::findChord(held, before)` gives a root, a third, a fifth and a confidence from the loudness of each pitch class, the
lowest note and the reading before. It scores the templates of triads and sevenths on each of the twelve roots, with a
bonus for a root in the bass, so inversions are found.

- One pitch class is a root with a major third and a fifth, unless it is the root of the chord before, whose third and fifth it then keeps.
- Notes that settle on no root keep the reading before, unless another is clearly better.
- It has no clock and no memory of its own, so a song's notes give one answer however they are reached.

Its input is `HeldNotes`, twelve levels and the lowest class. That is the place for a later listener that finds notes in sound;
none is built.
