# ADR-3520: a looping song is heard on every lap

Status: accepted

## Context

With a loop over the whole song, the song was silent from the second lap on. The picture went on. The audio callback and the
main thread both wrote `playing`, `playhead` and `atEnd`:

- at the song's end the callback cleared `playing`. The wrap is a seek, a seek did not set `playing` again, and the engine
  believed the player was still following, so nobody started it;
- a seek that arrived while the last block was mixed was overwritten by that block: playing stopped, or the position jumped
  back to the end.

## Decision

Each shared value of `AudioPlayer` has one writer while the device runs.

- The main thread writes `playing`, which now means "play was asked for and not paused since", and the place to seek to.
- The callback writes `playhead` and `atEnd`. At the song's end it sets `atEnd` and leaves `playing` alone.
- A seek is a target and a count (`seekRequested`). The callback answers with the count it has done (`seekDone`). Until they
  are equal the position is the target and the song has not ended.

`isPlaying()` is still false at the end of the song. What is new: a seek back from the end of the song plays on without a second
`play()`, unless somebody paused. The engine pauses the player when the piece itself ends, so a stopped piece stays silent.

The rule of ADR-102 is unchanged: sound at rate 1 only. Offline renders do not use the player.

## How it was checked

- A model of the two threads, one step for each atomic load and store, was searched completely: songs of 4, 5 and 12 frames,
  blocks of 2 and 5, with and without a loop, a piece longer than its song, and a person who seeks at any moment (157,005 states
  in the largest). The player plays whenever the piece runs and the song has not ended; a seek is never undone; the sound
  always comes back. The model assumes that both threads see each store at once; the code uses release and acquire.
- `tests/unit/test_song_loops.cpp`: the engine and the player themselves, with six block sizes.

## Consequences

Between two laps of a whole-song loop there was still a silence of 12 to 24 ms: the engine saw the end on its next frame.
ADR-3525 removes it. A loop that ends before the song does had none.

## Rejected

- Starting the player again at every wrap, in the engine. In the model that alone still goes silent, when the end of the song
  falls between the wrap's seek and its play. It needed a second repair on every tick, and it left the lost seek as it was.
