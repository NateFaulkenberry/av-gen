# ADR-3212: Song analysis does not detect chords, melody or odd time signatures, and says so

Status: accepted by the owner, 2026-12-25

## Context

The brief asked for chords, melody and time signatures. Each was looked at, and none is good enough to hand to an agent
that will build on it.

- **Chords and melody.** Both need notes. The one note reader with a usable licence, Basic Pitch, scored 0.16 (onset and
  pitch, 50 ms) on isolated melodic stems, against a target of 0.60 set before the trial. A mix is harder than a stem.
- **Time signatures.** Beat This! can say how many beats a bar has. When it did, it was right on 53 of 53 test songs (51 in
  4/4, 2 in 3/4). On 5/4, 7/8 and changing metres it gave no count: its bar lines score 0.34 on a 5/4 recording and 0.38
  on a generated 7/8 song. Much of the engine (bars, phrases, sections, cameras, the transport) assumes four beats, so
  real support is a project of its own, not a detector.

## Decision

Song analysis is finished without them.

- The tools never report a chord, a melody, a note or a detected 5/4 or 7/8.
- They say so where an agent reads: the descriptions of `audio.analyze_song`, `audio.get_song_overview` and
  `audio.find_events`, the first of the overview's `warnings` when four beats are assumed, the bar windows of
  `audio.get_timeline`, and the `audio-analysis` skill, which also tells an agent not to infer them.
- A bar length that Beat This! did count (three or more, four bars in five agreeing) is used as before (ADR-3204).
- The key stays: one key for the song and one for each section. It is not a chord.
- Existing projects are still analysed only when an agent is asked. A button in the timeline was considered and put off.

## Revisit when

A note reader with a usable licence reaches 0.60 on the same stems, or the engine's bars can hold a length other than
four throughout.
