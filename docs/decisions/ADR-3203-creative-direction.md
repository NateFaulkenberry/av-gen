# ADR-3203: The project's creative direction

Status: accepted, amended 2027-01-01

## Amendment, 2027-01-01: the agents keep it, and it is not in the interface

The person never filled the boxes in; the agents did. So Overview has no such card any more, and
`project.write_creative_direction` (the person's typing and Keep), which only the card used, is gone. The data, its place in
the project file, `project.get_state` and the agents' context are as they were. What is different from the text below:

- The assistant keeps the five texts up to date from what the person says, "avoid" too, says in one plain sentence when a
  change to them alters where the work is going, and answers plainly when asked what the direction is.
- No one can type a Yours text now, but older projects hold them. An agent still may not change one on its own initiative.
  When the person asks for something that goes against it, `project.set_creative_direction` takes their words in
  `personAsked`: the text is replaced, becomes a Draft, the answer names it in `replacedYours`, and the change record says it was done
  at the person's request. Without `personAsked` it is refused as before.

## Context

A project had no place to say what it is for. A person describes the world, the mood, the look and what to avoid in
Create's prompts, and the words are gone by the next request; an assistant starts each task knowing the scene and the
timeline but not the intent behind them. The direction has to be the person's to write and an assistant's to read,
and an assistant must be able to propose one without ever changing words the person wrote.

## Decision

- **Five short texts, kept in the project.** World, Mood and story, Look, Movement and Avoid, each at most 1000
  characters (counted as characters, not bytes). Saved as the project's `creativeDirection` block, only when some field
  has text, as `{"world": {"text": "...", "status": "yours" | "draft"}, ...}`. A project without text writes the file it
  always did, and a new project starts empty. A field the file holds that cannot be read is one load warning and is left
  empty; the project still opens.
- **Three states, enforced by the engine.** A field is Yours (the person's text), Draft (an assistant's text) or Empty.
  The rules are `params::CreativeDirection`'s, so every route goes through them: an agent fills an Empty field or replaces
  its own Draft; writing over Yours is refused. Typing makes a field Yours; Keep turns a Draft into Yours; clearing a
  field makes it Empty.
- **Two tools, and no other route.**
  - `project.set_creative_direction {world?, mood?, look?, movement?, avoid?}` is the agent's. Every text it writes is a
    Draft; there is no argument that says otherwise (the schema takes nothing else, so `status`, `owner`, `keep` and the
    rest are refused as unknown). A field holding the person's text is refused and left alone, per field, with the reason;
    the other fields named are still drafted and the answer lists both (`applied`, `refused`), so a call is never partly
    applied without saying so. When every field is refused the call fails (`PERMISSION_DENIED` for the person's text,
    `INVALID_ARGUMENTS` for a text over the limit) with the same list in `details.refused`.
  - `project.write_creative_direction {field, text | keep}` is the person's typing and Keep. A session refuses it for every
    client kind but Studio's own operator session (`api::mayWriteCreativeDirectionAsPerson`, checked in
    `Session::permissionDenial` before the tool runs), and `attachOffersTool` never offers it, lifecycle or not.
- **The block cannot be patched.** `creativeDirection` is a *snapshot-only* block (as `shaders` is, ADR-3186): the
  transaction snapshot and the edit history restore it, `document.patch` does not write it (it names
  `project.set_creative_direction` as the owner). The person's undo and redo restore it through the edit history, as for
  any block; each change is one undo step and marks the project edited.
- **An agent's restore never removes the person's text.** `project.restore_snapshot` and a transaction's rollback go back
  to the snapshot's text for every field except one that is the person's now and differs from the snapshot, which is kept;
  `project.restore_snapshot` says which in `creativeDirectionKept`. A draft does go back, as everything else does.
- **Held during a show.** Both tools are `liveShow: never` with `document.patch`, the catalogue's tier for an edit of the
  project document (each edit costs a whole-document snapshot).
- **What agents see.** The assistant's `<current-project>` block carries `creativeDirection` as `{"world": "yours: ...",
  "look": "draft: ..."}`, only the fields with text (an empty direction adds nothing), and `project.get_state` lists all five
  fields with their status. The assistant's role text says to work to the direction, never against Avoid, and to say what it
  would change in a field that is the person's rather than rewrite it.
- **Overview.** Five fixed multi-line boxes right after "What's in it", always all five, each with a status word (Yours,
  Draft, Empty) and a Keep button beside it. Keep is always drawn and is enabled only for a Draft. Nothing appears, moves
  or carries hint text. Typing shows Yours at once; the text is committed when the person leaves the box (one undo step);
  the box stops accepting at 1000 characters. The engine's text reaches a box only while the person is not in it and has
  nothing uncommitted, so an assistant's draft that lands while they type does not replace it, and their commit wins.

## The routes an agent could use

Every path that can write project state, and what each does to the direction:

| Route | Result |
| --- | --- |
| `project.set_creative_direction` | Drafts only; Yours refused per field |
| `project.write_creative_direction` | Refused for every client but Studio's operator session; never offered over attach |
| `document.patch` (project, scene; whole block, a field, remove, replace) | Refused: not a patchable block, and the scene document has no such key |
| `transaction.begin` / `commit` / `rollback`, `project.restore_snapshot` | Restore drafts and empties; never change Yours |
| `project.create`, `project.open`, `project.close` | Replace the whole project, with the file's own direction (a new project is empty); refused over unsaved changes; not offered over attach |
| `project.save`, `project.save_as` | Write what the project holds; `save_as` is the person's and not offered to any role |
| `project.apply_fix`, `project.localize_assets`, `project.refresh_assets` | Do not touch it |
| Every other mutating tool, given `creativeDirection` arguments | A sweep test calls each with hostile arguments and checks the block is unchanged |
| Raw file writes | The assistant has no file-writing tool (Read, Glob, Grep only); no tool writes a path of the project file |

## Tests

`tests/unit/test_creative_direction.cpp` (the value type, every route above, undo and redo, save and reopen, byte-for-byte
saves of a project without it, the agent's context, the live tier, and a guard that only the listed source files name the
block); the Studio E2E (`direction.*`, `project.direction-reopen`): click into a box, type, leave, undo, redo, Keep, an
assistant's draft while typing, the 1000-character limit, controls that do not move, the smallest window, and save and
reopen from Recent.
