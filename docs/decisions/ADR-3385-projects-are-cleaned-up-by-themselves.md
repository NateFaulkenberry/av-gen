# ADR-3385: Projects are cleaned up by themselves

Status: accepted (the owner approved the design on 28 Dec; "How much to keep" was added at the owner's request).

## Context

A project fills up with what agents make on the way. One real project held 50 GB after four rounds: 9,600 frames of motion
checks (26 GB), working data (5 GB), older pictures and clips (4 GB), versions of Blender sources, and prepared textures.
The scene itself needs a small part of that. Nobody wants to sort it by hand.

## Decision

- **It runs by itself**, after a round, once the project is saved and nothing has gone on for ten seconds: no request,
  render, show, recording, playback, edit or input, and no other copy of AV Gen on the same project. Anything that starts
  stops it between two files, and it plans again from the beginning later. It runs on a thread of its own (`ProjectCleaner`).
- **Another copy of AV Gen holds it off only when it uses the same project** (`ProjectUsers`). Each copy writes which folders
  it has open in a small record in the system's temporary folder for the person, before it reads them
  (`core/project_use.hpp`). It uses the project when one of those folders is in it, holds a link into it, or has a document
  that names something in it, or when its command line does. An older copy says nothing: a render or report is judged by its
  command line, and any other (a window, a render queue) holds the clean-up off, as it cannot be told. The records are looked
  at before every file, the list of processes at most every quarter of a second.
- **Files are deleted, not moved to a holding folder.** So the rules lean one way: a file goes only when a record says
  Studio or one of its agents made it, it still has the recorded size and SHA-256, and nothing uses it. No sure origin: it
  stays. A person's files are never touched.
- **A record outlives its clip.** The results are listed by their render records, so the record stays as long as a picture of a
  marked moment does; without it the person could not find the pictures they wrote notes on.
- **Recordings are the person's.** `takes/` is never touched, a render of a take stays whoever asked for it, and so does every
  sound file, wherever it is.
- **A round is a request that made something.** Create gives a question the number of the round to come; counted as a round, it
  would make the one on show an old one. So a request that ended with no change, render or agent work belongs to the round
  before it.
- **What uses a file** is asked of the project's documents, its history copies, the open project with unsaved changes,
  every state Undo and Redo can return to, approvals, notes, scripts, and the links inside Blender files that stay. When a
  record or a document cannot be read, nothing is removed and Settings says the clean-up is paused for that project.
- **Deciding and deleting are apart.** `planCleanup` is a pure function: facts in, one verdict and reason a file out.
  `runCleanup` takes only that plan, works only in `art/`, `renders/`, `assets/` and `.avgen/studio/kept/`, follows no link,
  and looks at each file again just before it goes. A copy goes only while its twin is there, and a
  model nothing uses only when a Blender source that stays holds something by its name. A small copy is written before its
  original goes. An imported model's entry leaves the asset list with it, also after a crash between the two.
- **Two settings**, for the person only: on or off (on), and how much to keep. All three levels keep the current round and
  everything in use, approved or marked.
  - Least: one clip and a few small pictures of the round before.
  - Balanced: also a few small pictures of the round before that, two clips from all older rounds, the round before's data and
    what its scripts name (not pictures), and unused materials.
  - More: the last three rounds' pictures and clips as made, and a few small pictures and two clips of each older round.
- **The clip kept of a round** is the most complete one. Clips within a tenth of the round's longest count as full-length; of
  those a final goes before a check at the live picture's quality, then the larger picture, then the newest. Shorter ones
  follow by length. A clip's length is the frames it holds, not the range asked for. Of older rounds, each round's best is
  weighed before a second one of any round.
- **Small copies** are JPEGs of at most 1280 pixels in `.avgen/studio/kept`. The results panel and `output.list`
  (`smallCopies`) show them in place of the original. A marked clip leaves a picture of each marked moment, each
  with a card and its own notes. The clip itself stays when a moment cannot be told or a note on it is not sent yet.
- **Prepared textures** (ADR-3124) move from `<project>/.avgen/gpu-textures` to one folder in the person's caches, shared by
  content, at most 10 GB, the least recently used going first. The old folder goes when no other copy of AV Gen uses
  the project, since an older one may read it.
- **Fewer frames in the first place:** an agent's PNG or EXR sequence of more than 120 frames is refused with the way to do
  it as a clip. At Studio's default bit rate, on three real shots, a clip kept 87 to 93% of the fine detail and of the shimmer
  between frames, so flicker smaller than a pixel is judged on a few PNG frames. A person's renders are not limited, and
  frames the person asked for (`deliverFrames`) are rendered and left alone by the clean-up.

- **It starts by itself** through `CleanupHost`, which needs no window: Studio's frame and the test
  `test_project_cleanup_auto.cpp` drive the same code.

## Consequences

A deleted file cannot be brought back. One damaged line in a project's history stops its clean-up until the line is
repaired. `tools/avgen_cleanup_plan <project> <least|balanced|more>` prints a plan and removes nothing.
