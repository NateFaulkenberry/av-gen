# ADR-3392: A song's looks are a function of the song

Status: superseded by ADR-3421

## Context

A picker (ADR-3391) carries state: what was shown, when, what waits for its beat. A scrub has to land on the look a play shows there, and a render has to draw it, at any frame rate. In front of a live input
there is no song to be a function of, and there the picker should carry on from last week's show.

## Decision

`app::LookPickers` runs in one of four ways.

**A song.** The pickers are stepped once over the song on their own 60 Hz grid, on the signals a seek's replay rebuilds (ADR-870, and the sources that are pure in time), with the timeline's tracks on the
pickers' parameters. The result is a list of changes. Every frame, played, scrubbed or rendered, reads the list at its second. It grows as far as it is asked for and is made again when the song, the tempo,
a picker or such a track changes. The kept memory is not used: the same project gives the same looks tomorrow.

**A live input** (or a live scene with no song): the picker steps with the frames on the whole bus, and begins with the memory of earlier shows.

**Taken over.** During a song a person's Next, favourite, hold or lock, or a trigger that only exists live, makes the picker run free from the look that shows. Moving the playhead gives the song its looks
back, unless a hold or a lock is still on.

**A take.** The look at the start is in the take's setup and each change is written to `events.log`, one line a slot (`look`). A look still coming in when Record is pressed is in the setup too (`fades`), and goes on from where it was. Playback shows them and chooses nothing. An older AV Gen skips the lines; an
older take has none, and its pickers choose for themselves from the seed with no memory, so it plays the same way every time.

A picker writes the parameters' **finals**, after the timeline and before the routes. The bases are never touched, so no save, undo or dirty mark can come from a look. A layer's own opacity still counts
(the two multiply), and a route still moves what a look set. When a picker drives a palette's selector, a seek replays the selector on the song's looks, so its blend lands where a play has it.

The parameters `picker/<name>/next, hold, favourite, transition, minHold, lock/<slot>` are the performer's hands, for a pad or the timeline. None is saved; the block says how the project starts.

**The memory of live shows** is a file per project in AV Gen's settings folder, by the options' names. It is written when a show ends, and otherwise now and then outside one. Never in the project: a show
leaves the project as it was saved.

## Consequences

- Signals of set pieces, contacts, MIDI, control sources and scene states are not on the record. `look_picker.set` and `list` say so for each trigger that names one.
- The first frame after a change of song or picker computes the record up to the playhead.
- A saved favourite does not make the record again, unless the timeline goes to favourites.
- A picker cannot be driven by a route: `next` and the rest are not modulatable, because a route's output is not on the record.
