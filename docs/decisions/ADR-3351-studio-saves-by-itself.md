# ADR-3351: Studio saves by itself, and keeps what a save replaces

Status: accepted. Builds on ADR-3158 (the save when a Create request ends), ADR-440 (the close gate) and ADR-3320 (what a
person holds is not saved as the knob's value).

## Context

Work lived only in memory between saves. A crash lost it. Saving often is no answer by itself: a save that replaces the
person's last one can lose something they meant to keep.

## Decision

Autosave is on by default, every 5 minutes, with one switch and the interval in Settings.

**When it writes the project's own files.** The project has a file, has unsaved changes, and something changed since the last
write. While a mouse button
is held or an edit is open it waits, two minutes past due at most, and then writes the recovery copy instead. A text field
with the cursor left in it is not a hand: only input counts. During a live show nothing is written, neither the
files nor a recovery copy.

**Quiet moments.** A due write (of either kind) waits until nothing is playing and there has been no input for 2 seconds.
It waits at most 2 minutes past due, then writes anyway: someone may leave a piece playing for hours. A show still holds it.

**When it writes a recovery copy instead.** While an agent request runs; for an example or anything in the app's own content;
for a folder that cannot be written; for a project that was never saved; and when the project or scene file on disk is not
what was last read or written (someone else changed it; the person is told). The copy is `<name>.recovery.json` beside the
project, or in the preferences folder's `recovery` when the project's folder is not ours to write. It is removed by a save, by
an ordinary close or quit, and when the request it covered ends.

**What counts as a change.** The project's revision differs from the last write's, or an edit was made inside an open
transaction since. A request is one transaction, and its revision moves once for all of it (ADR-2154, ADR-3156): taken alone
it gave a long request one copy, of its first edits, and none of any later one (found 28 December 2026). A write that failed,
or was dropped because a save was made meanwhile, is still owed and is tried again an interval later.

**Saying why nothing is written.** Unsaved changes with nothing written for 5 minutes past the interval are logged with the
reason, once per reason until the next write: a show or Perform is open, nothing changed since the last one, a write or a
save has not finished.

**The person's last save.** Before a save's files are replaced they are copied to
`<project>/.avgen/history/<date time> <saved|autosave>/`. The newest `saved` version is never deleted. Up to 5 autosaves are
kept and the folder is capped at 2 GB per project. Only folders with this feature's marker are ever deleted. If the copy
cannot be made, nothing is overwritten. The same is done before ADR-3158's save.

**Autosave does not count as saving.** The engine's saved baseline does not move, so the project stays unsaved and closing
still asks. "Don't Save" puts the last own save back (the autosaved files go to the history). So does undoing back to it.

**A project and its scene are one write.** Both are written to temporary files, then a journal, then renamed. A journal left
by a crash is finished by the next load, which puts the earlier pair back. Putting an earlier version back is journalled the
same way.

**After a crash.** Opening a project with a newer recovery copy asks which to open. The recovered one opens as the project,
unsaved. Choosing the saved one keeps the copy with the earlier versions. A never-saved project's copy is offered at the next
start.

**File > Earlier Versions** lists what is kept; choosing one keeps the current files first, then reopens the project from it.

**Where it is off.** Headless runs, `serve`, `call`, scripted and measured windows, unless a test turns it on.

**What the frame pays.** The documents are built on the engine's thread, at most once an interval. Reading the scene file
back (to check it can be read, and to record what the session holds that it does not), turning documents to text, hashing,
copying and writing are on a thread of their own, over data nothing else holds. Both files come from one moment, and they
are the bytes Save would have written then. Reading the file on the frame had cost 2.4 seconds on the largest project
(a 164 MB scene, mostly scattered-point arrays).

Measured on that project (load average 15 to 54, seven runs, median / worst longest frame): an autosave after knob changes
32 / 36 ms, after a scene edit 124 / 128 ms (the live scene is turned to JSON on the frame; the wait for a quiet moment is
for this). Save itself is unchanged at about 2.3 seconds, most of it the same file read, which it could later move too.
