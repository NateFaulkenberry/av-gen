# ADR-3245: A patch is judged by the blocks it changed

Status: accepted. Extends ADR-2152 and ADR-2680.

## Context

`document.patch` refuses what the patch made wrong: it checks the scene before and after against the schema and answers with the
findings that are new. On All You Got the two checks took half a second for a new background colour.

## Decision

- **A top-level block that is equal on both sides is left out of both checks.** The schema check and the check for keys nothing reads take one
  block at a time and judge it by its content alone, so an equal block has the same findings on both sides, and none of them is new.
- **What the schema requires at the top stays in**, and a document that is not an object is checked whole.
- **References between blocks are not this check's.** A cue, a route or a contact rule that names something gone is the loader's to refuse
  or to keep, and it reads the whole patched document as before.
- A test compares the two ways, words included, over every scene edit of the undo sweep, each of them broken in several
  ways, and nodes taken away, renamed and doubled under everything that names them.

## Consequences

- A patch in `nodes` still has every node checked, because the check answers with the first error in a block.
