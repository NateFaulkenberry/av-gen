# ADR-3421: Chords are signals, and what they look like is the project's

Status: accepted. Supersedes ADR-3391, ADR-3392, ADR-3397 and ADR-3398; amends ADR-3396.

## Context

Colour wheels bound to the chord and pickers that never repeat a look were each made for one kind of show, and each had become a
section of the project file, a set of tools and a panel of its own. The owner wants such things solved in the project that needs
them. What was missing for that were a few small parts that any project can use.

## Decision

Both sections are gone, with their parameters, signals, tools, schema and panels. Nothing reads them: a project that still has one keeps
the key in its file, unused. Look memories already in a person's settings folder are left there.

**The chord is five signals** in every project: `chord.root`, `chord.minor`, `chord.fifth`, `chord.confidence` and the event
`chord.change`. `sonic::ChordListener` takes a chord up once it has stood for 0.04 s, a single note for 0.12 s, what is left after a
release for 0.25 s. It is part of the replayed signal state (ADR-870), so a song's notes give the same chord played, scrubbed and
rendered. The keys win while one is held, with live input on or off; `notes.*` no longer follows the keys with live input off.

**A palette can be chosen by a route.** `palette/select` was replayed on a seek only for the selector's own advance signal. A route
onto it is now part of the control replay (ADR-1168), so a scrub lands as far through the blend as a play. `palette` is a block
that `document.patch` writes.

**A `random` source can choose among steps**: `steps`, `start`, `fadeSeconds`. It never draws the step it is on. `random.<name>.<k>` is
how much of step k shows, as a part of what it and the steps under it show, so layers drawn in that order cross with no dip, and it is exactly 0 for one that is gone
(ADR-3390: not drawn). A trigger may be a level that rises past 0.5; one that rises in the first second is how things began, like the first beat of a song. There is no memory: with several such sources nobody can tell.

**What counts from the start is counted again on a jump.** In the editor, and with no analysed track, a seek replays the sources and
the routes that move macros, sources and the palette, when one of the two above is in the project and nothing but the song moves
it. With live input there is no song to count from, and the choice stays where it is. A take's setup holds the place of every
such source, so one started in the middle of a fade goes on from there.

**`performControls`** lists parameters the project puts on the Perform page: slider, switch, button or choices. They are ridden as
the page's own are (ADR-2416): not undone, kept in a take, asked about when the show ends.

## Consequences

- A take recorded with a look picker plays without its looks; the lines are skipped.
- A value that goes through a macro arrives a frame after the choice. A new layer shows nothing on that frame, so this is not seen.
- A shader's own persistent target is still not replayed on a seek.
