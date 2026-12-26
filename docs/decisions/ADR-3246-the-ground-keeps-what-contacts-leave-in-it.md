# ADR-3246: The ground keeps what contacts leave in it

Status: accepted

## Context

Every answer to a contact so far is over within seconds (ADR-3238). A print in snow is not: it should be there for the rest
of the piece, and be there after a scrub to any second.

## Decision

- **`mark` is one more kind of answer**: a row of the same table, so its format, refusals, overrides and undo are what the
  others have. It is a foot, a hoof, a round dent or a trail; what lands leaves a dent whatever the rule says. It has a
  depth, a rim, wetness, a stain, a glow, and how far it flattens grass. There is no snow or mud in the engine: those are
  settings, and the skill gives them.
- **It lasts the whole piece unless a rule gives it seconds.** Wetness and glow leave in their own time, 60 seconds unless
  told otherwise.
- **Marks are kept beside the log and added to as it grows** (`contact::Marks`), and made again from the log after a seek.
  They remember nothing the log does not say. How much is left of one follows from the second alone. So a play, a scrub, a
  scrub back past its making and a range render show the same.
- **Only the ground takes them**: ground, floors and rocks. Not water, plants or characters. Nothing that moves is ever
  recorded as ground, so no mark is left hanging where a moving thing was.
- **A trail follows the log's path of a body** and a print its steps.
- **8,192 for characters and 8,192 for crowds.** When there are more, the newest show. A newer one takes its place over a
  second and the last quarter of the places fade, so the oldest thins away and never goes at once.
- **A crowd wears the ground.** A quarter of its share are its newest prints. The rest are places 0.7 m across, more of each
  trodden at its 1st, 3rd, 8th, 20th and 45th step. Such a place is drawn as prints over one another, as deep as the ones it
  takes over from, and only as those make room: nothing that shows goes. How many there are depends on the ground a crowd
  covers, not on how long it walks.
- **A place marked over or under another is of another storey**, as a bridge and the ground below it are. A mark takes the
  storey of the marks near it at its own height, so a ramp is one from end to end.

## Consequences

- Looked back over at the end of a four-minute piece: 0.05 ms a frame, and once after a seek 8 ms for 16,000 steps of
  characters or 50 ms for 96,000 of a crowd of two hundred.
- A third storey over the same place shares the second's, and the higher of the two shows.
- A crowd's steps are kept up to about a million, two hundred people for three quarters of an hour. After a scrub in a
  longer piece the first worn places are missing.
