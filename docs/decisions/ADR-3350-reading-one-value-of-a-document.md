# ADR-3350: Reading one value of a document

Date: 2026-12-26. Status: accepted.

## Context

No tool answered one value of a scene or project document. `document.get` returns the whole document, which is too long
for one answer on a real scene; `scene.get_node` shows a fixed summary of a node; `document.schema` describes keys, not
values. An agent read values by sending `document.patch` with a `test` operation meant to fail and reading the found
value out of the refusal.

## Decision

`document.read {pointers, document}`, read-only:

- One to 32 JSON pointers per call, against the same document `document.get` returns: the scene as it is in memory, saved
  or not (or the document a project save would write).
- A long value is shortened: short members are shown, long ones are named by kind and size, an array gives its length,
  its items' names and its first items. A longer pointer reads further.
- A pointer that does not exist is answered, not refused: `found` false, `nearest` (the closest key that exists) and the
  keys at that level. The other pointers of the call are still answered.
- Every role that may only read gets it, as any read-only tool. During a show it is held, like `document.get`: it
  serialises the whole document to read one value.

It reads the authored document. A change that makes agents' reads leave out what a person is playing live changes
nothing here.
