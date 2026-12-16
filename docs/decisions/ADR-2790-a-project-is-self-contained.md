# ADR-2790: A project is self-contained: nothing new names a file outside its folder, and what comes from an example is copied in

Status: accepted (2026-12-14), ui/114-self-contained-projects

Builds on ADR-2208 (the asset root), ADR-2171 (`project.save_as` copies the old folder's files), ADR-2274 (import copies).

## Context

Owner, 2026-12-14: example projects will be deprecated, and a project must not reference anything inside AV Gen's
examples or install folders. A project made from an example (`project.open` of the example, then `project.save_as`) copied
only what was under the example's folder; the example's music and models outside it stayed referenced from the install.

## Decision

1. Inside the project is anywhere under the project folder (`audio/`, `assets/`, any sub-folder). Outside is everything else,
   including AV Gen's examples. Only outside files are reported, listed and imported; a file under the project folder is
   never moved or listed.
2. Layout of what is copied in: audio (the music, its clips, stems) goes to `<project>/audio/`, where the project's stems
   already live; models to `assets/models/`, environments to `assets/environments/`, textures to `assets/textures/` (what
   `asset.import` has always made). `audio.import_stem` now writes to `audio/` too (it wrote `assets/audio/stems/`); a stem
   in `audio/` has no asset id and no manifest entry (the manifest lists what is under `assets/`).
3. Every way a project could come to name an outside file now copies it at that moment:
   - `project.save_as` (and so New Project from an example) runs `Engine::localizeReferences` after the folder copy: the
     music, clips and stems that are still outside, and the scene's node assets and light rig, are copied into the new
     folder and the references rewritten. A copy the session may not read is left and named (`notCopied`).
   - `scene.create_node` with a model outside the project copies it into `assets/models/` and the node names the copy.
   - `document.patch` of `assets.audio` or `assets.stems` refuses a file that was not already named and is outside the
     project folder, and says to import it first. (Undo and rollback still restore old references: they do not go
     through the patch tool.)
   - `asset.import*` and `audio.import_stem` always copied.
4. The asset report lists one row per file: the music is the track and its clip, and the same file was listed twice.

## Consequences

A project made from an example carries its music and models. Environment maps and shader layers named by the project
document are still reported but are not imported (neither is in a captured edit block, so an import of them could not be
one undo; no tool or flow in the app creates such a reference).
