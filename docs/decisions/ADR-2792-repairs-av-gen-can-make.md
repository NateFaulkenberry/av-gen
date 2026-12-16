# ADR-2792: Overview offers a Fix for the warnings AV Gen can repair deterministically

Status: accepted (2026-12-14), ui/114-self-contained-projects

## Decision

`project.list_fixes` (also in `project.get_state` as `fixes`) lists the repairs on offer, and `project.apply_fix {ids?}`
makes them as one undoable edit, unsaved afterwards. Kinds:

| Warning | Fix | Why it is deterministic |
|---|---|---|
| The assets folder is missing | Create It | `mkdir assets`, nothing else changes |
| A reference to a missing file (stem, music, clip) whose file is now in the project folder | Relink | same name, size and hash as the reference records: the loader's own relink, run again |
| A stem "lines up with the mix N ms later/earlier than its offset" | Set the Offset | the stem-set check's own correlation search found one lag (match 0.5 or better); the offset becomes offset + lag |

Not fixable, no button, nothing shown: a stem that "does not match the mix within +-500 ms" (another song's stem, or an
offset further out: AV Gen does not guess); a missing file with no copy in the project; a file that cannot be read or
may not be read; a scene that did not load; the assets folder not writable; every load note about a setting that is
"no longer read", "ignored", "dropped" or "kept but not read" (they are not written back, so the next save leaves them
out: saving is the repair); a relink the loader already made ("relinked X -> Y": saving writes it); dead routes and
timeline targets (a creative decision).

Stem offsets: AV Gen already has the search (ADR-1632) and has always reported the aligning offset in the warning; the fix
applies exactly that, and only when the match is clear. The earlier rule "AV Gen never corrects an offset" (ADR-1520)
holds for everything the search is not sure of.
