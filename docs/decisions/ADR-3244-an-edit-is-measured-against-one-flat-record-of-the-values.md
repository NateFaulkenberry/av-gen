# ADR-3244: An edit is measured against one flat record of the values

Status: accepted. Extends ADR-3242 and ADR-3276.

## Context

An edit that may change the scene's structure reads every parameter's base value before it and after it, twice: for the undo step
(ADR-3242) and to know what a save must write (ADR-3276). All You Got has 58,000 parameters. Each reading made a string, a
vector and a map entry for every one of them, and the reading after looked each up by its path. Adding one node there cost over
a tenth of a second, nearly all of it this.

## Decision

- **`params::BaseRecord` is one block of paths and one of values**, in the set's own order. It holds copies and no pointer, so
  a parameter may go, or be registered again, while the record stands.
- **It is walked in step with the set.** Where the two differ, because something was removed or registered in between, an index is built
  and the paths are looked up. A test walks it after every such change.
- **`params::RecordedBases` puts the recorded values in** for as long as the scene is written once, and the present ones back when it goes.
  The undo step and the save's comparison use the same one.
- **The scene is written once before an edit.** The rollback point, the undo step and the save's comparison hold the same text, which nobody
  changes. Only the call that has just taken its own rollback point passes it on; an edit inside a transaction that was open
  already writes its own. After the edit each reading still writes the scene for itself: a stale copy there would be a wrong undo.
- **Origins are pinned for what is new.** An origin is only ever added between two openings of a document, so only the parameters
  registered since the last time are asked for one.
- The rollback snapshot's parameters go into their map in order, and a transaction's summary compares the two maps where they
  stand. The oldest rollback point is freed on another thread.

## Consequences

- Same steps, same summaries, same files: nothing that is written or compared changed.
- An undo step names the values that departed with a deleted node in the order they were registered, not in a map's.
