# ADR-3525: the player wraps at the song's end by itself

Status: accepted

## Context

A loop over the whole song had 12 to 24 ms of silence at each wrap (measured, by block size), more than a seek while playing. At a
seek, or at the end of a looped part, the song goes on supplying samples until the callback makes the seek at its next block. At
the song's end there are none left: the rest of that block was silent, then the engine had to see the end on its next frame and
seek, and then the next block had to come.

## Decision

- The engine tells the player where to go on at the song's end (`AudioPlayer::setWrap`), on every frame that the player is followed
  and whenever it is started. Only for a loop that ends where the song does, to a sample. A piece that is longer than its song has a
  silence to keep, and a loop that ends before the song is the engine's as before.
- The callback goes on from there in the same block and marks the jump for the analysis. It writes only `playhead`, which is its
  own, so each shared value still has one writer (ADR-3520). `wrapTo` is the main thread's.
- The engine finds out because the position went back, and resynchronizes all that a seek does except the player.

The old way, an engine that sees the end and seeks, stays for a player that was not told in time.

## How it was checked

- The model of ADR-3520 with the wrap in the callback, a loop that starts after the song does, a loop switched on and off at any
  moment and a person who seeks at any moment: searched completely, 907,894 states in the largest. A player told to wrap never runs
  out, and the engine never sends it back a second time. Three faults put into the model on purpose were each found.
- `tests/unit/test_song_loops.cpp`: every sample heard once and in order, and the marks for the analysis, for eight block sizes; no
  gap through the engine for six.

## Consequences

- The picture follows a wrap on the next frame, as it does with a looped part.
- A loop switched off in the frame in which the song ended can still play on from its start.
- An arranged song is rounded up to whole samples and can end with one sample of silence that its file does not have. It is heard
  at the wrap as one sample of 1/48000 s, and was left alone because offline renders use the same arrangement.
