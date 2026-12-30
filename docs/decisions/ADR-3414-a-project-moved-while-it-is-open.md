# ADR-3414: A project renamed or moved while it is open

Status: accepted

## Context

A project is one item in Finder, so it gets renamed and moved like any file, also while Studio has it open. Studio wrote to the path the project was opened from, and most writers make missing folders. So the
next autosave, journal record or picture made a second folder of the old name with a few files in it, and later work went there.

## Decision

- A folder that is gone from under an open project is never made again. Saves, autosave, the journal, takes, renders, attached files and the art applications ask first and refuse with one text: where the project
  is now, and that Save As keeps the changes.
- The folder is held open without keeping its disk busy, so its new place is known after a rename or a move on the same disk.
- Save As works from that place: the session's files are looked for there, so the assets come along. A Save As that is refused leaves the session as it was.
- The recovery copy is written at once, with autosave off too, and lies beside the project in its new place; in AV Gen's own folder when the project was deleted, is in the Trash or cannot be written. Don't Save
  keeps it in this case, because Save was not possible: opening the project again offers it.
- Studio says it once, when it notices.

## Consequences

- Save does not follow the project to its new name by itself. It could, now that the place is known; it would then write to a folder the person moved for a reason Studio does not know.
- A project moved to another disk is a copy and a deletion, so its new place is not known. The changes are kept the same way.
