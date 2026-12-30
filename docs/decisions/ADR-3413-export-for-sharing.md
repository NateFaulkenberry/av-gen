# ADR-3413: Export for Sharing

Status: accepted. Replaces the bundle of ADR-019 and ADR-3278.

## Context

A project gathers much that is only the work on it: chats, tries, review pictures, history, unused models. Sending the project's folder sends all of it, with full paths of the sender's Mac in many files. Export
Bundle left most of that out, but stopped Studio while it ran, wrote a plain folder and kept the paths.

## Decision

- The copy is a package (ADR-3411) made from the files the project uses. Nothing else is copied, so a new kind of work file is left out without a rule for it.
- Three things can be added, each off every time: the Blender and Houdini sources of the used models, the finished videos, the live recordings.
- Every string AV Gen or its agents wrote loses its full paths: the project's own files keep their place in it, others keep their name. Source files and models are left as they are.
- `credits.txt` and `licences/` are written from the manifest, the notes beside fetched files, the published performances, and licence files beside the used ones. What was fetched but matches no used file is listed
  as possibly part of a model, because a picture inside a model cannot be told apart.
- The main thread only writes a snapshot of the document. A second process of the same program does the rest at low priority, with no window, GPU or sound. It ends when Studio does.
- It works in a hidden folder beside the target, opens the finished copy with a new engine, compares it with the project, and only then renames it. An old item is moved aside first and goes back if that rename fails.
- A hidden folder left by a program that was ended is removed by the next export there, only when it holds our mark and the process in the mark (number and start time) is gone. An old item found in it goes back first.
- One export runs at a time, for the sheet and the tool together.
- `project.export` is the orchestrator's alone. It never replaces anything. Studio's assistant may write in the open project's folder only, and that stays so: without `path`, the copy goes to one place AV Gen
  chooses beside the project. A `path` is judged as every other write is.

## Consequences

- `--export-bundle` and Export Bundle are gone, with no alias.
- A source is found by the name recorded in the manifest, then by equal bytes in `art/out`, then by the model's name. A model that was renamed by hand before this has none, and the sheet names it.
- A `.blend` or `.hip` can hold paths of its own. The help and the tool say so.
