# ADR-3251: An edit keeps what has touched what

Status: accepted. Extends ADR-3230, ADR-3242 and ADR-3248.

## Context

Adding, deleting or changing one object builds the scene's drawn parts again, and with them the list of things a body can
touch. The record of contacts was begun again each time. Everything that answers contacts reads that record, so in a piece that
is playing an edit of a prop stood every trodden plant up at once, however far from the prop it was.

This is what ADR-3248 listed as distant plants whose single pixels differ after an edit. The renderer was not at fault: the
plants were given another lean.

## Decision

- **Among the same bodies, what has happened stays.** The same bodies are the same names, skeletons, sizes and shapes in the
  same order, with the same planned contacts and the same crowd. Anything else begins the record again, and the characters are
  replayed to the playhead (ADR-3242).
- **Only what touched a changed thing is forgotten.** Each thing a contact can name has a fingerprint: where its copies are,
  their shape, their numbers and what they are made of. A record that names a thing whose fingerprint is another is dropped,
  since its copy may now be another plant and its ground may be gone. The terrain is one such thing.
- **What is touching now is found again by name, copy and place.** Plants are numbered afresh when the scene is built.
- **A thing at rest on something that changed is asked again**, though it has not moved.

## Consequences

- An edit of a prop leaves every lean, glow and print of the piece as it was. An edit made in place that changes the
  ground, such as deleting it, takes those on it until a scrub. A patch of the scene's document replays the piece to the
  playhead, so its prints are at once those of a play on the ground as it now is.
- A play that was edited, a scrub and a render agree after the edit for everything that was not touched by it. A scrub or a
  replay works the whole record out again from the scene as it now is.

## Limits

- An edit of one copy forgets the contacts of every copy under the same name until the next scrub or replay.
- Another model is told apart by how much there is of it and a thousand of its corners, not by every one.
