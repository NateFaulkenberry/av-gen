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

- Studio then goes on with the project in its new place: `Engine::followRename` and `FolderMove`. It is certain that it is the same project, because the folder was held open all the time and its record (or, in a
  plain folder, the project file itself) is still in it. The document, the undo history, the assistant's conversation and everything on screen stay; the title, Save, autosave, the recovery copy, Recent, the set list,
  finished and queued renders and the assistant's folder get the new name. It says so once.
- It is not followed into the Trash, and not when another item has the old name.
- It waits while something works with files under the old name: the assistant's request, a recording, a show, an export, a change being made. The render queue waits with it. A render that runs or waits does not hold it
  up: a sequence is written into its own folder, held open, and a render that has not begun gets the new names.

## Consequences

- A project that was taken along to a folder with other neighbours names a file outside itself (`../song.wav`) by its whole path from then on, and has to be saved again.
- Renaming only the project file inside a plain folder is not followed.
- A program that uses AV Gen without Studio follows nothing by itself; Save says where the project is.
- A project moved to another disk is a copy and a deletion, so its new place is not known. The changes are kept the same way.
