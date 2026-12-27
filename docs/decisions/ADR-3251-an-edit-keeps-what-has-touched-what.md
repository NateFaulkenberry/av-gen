# ADR-3251: An edit keeps what has touched what

Status: accepted. Extends ADR-3230, ADR-3242 and ADR-3248.

## Context

Adding, deleting or changing one object builds the scene's drawn parts again, and with them the list of things a body can
touch. The record of contacts was begun again each time. Everything that answers contacts reads that record, so in a piece that
is playing an edit of a prop stood every trodden plant up at once, however far from the prop it was.

It was found while looking for why single pixels of distant plants differ after an edit (ADR-3248). It is another fault, and
that one is still there: see the limits.

## Decision

- **Among the same bodies, what has happened stays.** The same bodies are the same names, skeletons, sizes and shapes in the
  same order, with the same planned contacts and the same crowd. Anything else begins the record again, and the characters are
  replayed to the playhead (ADR-3242).
- **Only what touched a changed thing is forgotten.** Each thing a contact can name has a fingerprint: where its copies are,
  their shape, their numbers and what they are made of. A record that names a thing whose fingerprint is another is dropped,
  since its copy may now be another plant and its ground may be gone. The terrain is one such thing.
- **What is touching now is found again by name, copy and place.** Plants are numbered afresh when the scene is built.
- **A thing at rest on something that changed is asked again**, though it has not moved.

- **A thing moved or reshaped in place is noticed in the next drawn frame.** A drag, a typed number and a tool that sets a
  parameter do not build the scene again, so the contacts went on with the thing where it had been until something else did.
  Now the parameters that place and shape things count their edits, on a counter the composition shares with them. It keeps
  no pointer to them, since they are taken away and made again by edits that build nothing. No other parameter counts, so a
  fader on a glow costs nothing here. While a thing is being dragged it is looked at when the drag begins and
  again once it has rested for twelve frames, because that look is dear: 42 ms in a scene of 1,301 things and 8 ms in one of
  95, measured on a busy machine.
- **Not in front of an audience.** While performance mode is on, a moved thing is not looked for at all, not even by a jump or
  a loop, because that look would drop a frame. It happens once, in the first frame after the mode is off.

## Consequences

- An edit of a prop leaves every lean, glow and print of the piece as it was. An edit made in place that changes the
  ground, such as deleting it, takes those on it until a scrub. A patch of the scene's document replays the piece to the
  playhead, so its prints are at once those of a play on the ground as it now is.
- A play that was edited, a scrub and a render agree after the edit for everything that was not touched by it. A scrub or a
  replay works the whole record out again from the scene as it now is.

## Limits

- What touched a thing before it was moved is forgotten, and not worked out again until the next scrub. What touches it after
  the move is the same played, scrubbed and rendered.
- A thing whose own place is set in every frame, by a fader that never rests, is found where it was when that began.
- In performance mode feet, plants and a hand on a generated shape go on with a moved thing where it was before the show, until
  the show is over. A scene that is built
  again during the show, by an edit of its things, is looked at then: building it costs more than the look.
- What moves the whole scene (its root's scale and turning) is not among those values.
- An edit of one copy forgets the contacts of every copy under the same name until the next scrub or replay.
- Another model is told apart by how much there is of it and a thousand of its corners, not by every one.
- Single pixels still differ in the frames after an edit, on the edges of plants. In Glowmere Valley 3 at 960x540, adding and
  deleting an empty group changed 4,508, 4,403 and 2,270 pixels of the next three frames, 326, 321 and 230 of them by more
  than 8 of 255 and the most by 116. The leans, the copies and the settings of the plants were the same with and without the
  edit, and a new renderer showed it too. Its cause is not known.
