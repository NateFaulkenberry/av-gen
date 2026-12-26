---
id: start/projects
title: Projects and Files
category: Getting Started
summary: What a project holds, what it does not, and every file type AV Gen can open.
order: 14
tags: project, save, load, files, assets, bundle, examples
keywords: how do i save my work; what is in a project file; where did my file go; can i move a project to another machine; what files can i open
related: audio/song-analysis, start/interface, rendering/offline-render, troubleshooting/projects-and-assets
features: command.file.save-project, command.file.export-bundle
---

# Projects and Files

A **project** is a single JSON document holding everything you authored: parameter values,
modulation routes, sources, presets, the timeline, the sequence, composition layers, render
settings, MIDI and OSC bindings, and references to the files it uses.

Format `avgen-project`, currently version 4. A project written by an older version is upgraded in
memory when it is opened; the file on disk is only rewritten when you save.

## What a project saves

| Saved | Not saved |
|---|---|
| The parameters you changed (your **overrides**), as base values | Parameters still at the scene's own value — the scene file keeps deciding those |
| Modulation routes you created | Routes a procedural graph or an entity creates for itself |
| Sources, presets, world macros, scene states | The audio you were playing at the time |
| Timeline tracks and cues you authored | Timeline tracks the sequencer baked from your shots |
| The sequence itself | Composition layers the sequencer made from overlay cues |
| Composition layers you made by hand | |
| References to the audio, scene, environment and shader files | The contents of those files |

**A project saves overrides, not a snapshot** (ADR-2132). A project's parameters are applied over its
scene, so a saved value is one the scene file can no longer change. A save therefore writes a parameter
only when its value differs from the scene's own (or, for an engine setting, from the default), or when
the project file already named it. Edit the scene file afterwards and the change shows, unless the
project overrides that parameter.

**What AV Gen does not understand, it keeps.** Parameters this build does not register and top-level
keys it does not read (`sonicScene`, a `_note`, a newer version's block) are written back unchanged.

**Projects saved before this** carry every parameter, so scene edits do not reach them. Opening one
says how many values only repeat the scene. Nothing is rewritten for you; to clear them:
`avgen --project p.json --drop-pinned-overrides --save-project p.json`.

The two "not saved" rows about baked output are deliberate. A sequence *is* a set of timeline
tracks; saving both means the next load reads the saved ones and then bakes another set, and two
tracks writing `camera/position` is not a blend — it is whichever ran last. The file holds what you
wrote, and the bake is recreated from the shots it came from.

## Asset references and relinking

Every file reference is stored as a path relative to the project, plus the file's size and a
SHA-256 of its contents.

If a referenced file has moved, AV Gen searches the project's folder for it: files with the same
name, those of matching size first, and — when a hash was stored — only a candidate whose contents
match. A successful relink is reported as a warning, naming both paths. A file that cannot be found
is reported as missing and **the rest of the project still loads**.

## Export Bundle

**File ▸ Export Bundle...** produces a self-contained folder:

1. `project.json` and its scene, `project.scene.json`, at the top. They hold what is open now, unsaved
   changes included.
2. A copy of every file the project uses. A file from the project's own folder keeps its place; one
   from anywhere else goes into `audio/`, `shaders/` or `assets/`. Two different files with one name
   are kept apart: the second is suffixed `-2`, and so on.
3. Every model brings the pictures and data files it names, in the folders it names them in.
4. Scene files are rewritten so their own references point inside the bundle, nested scenes included.

The new scene is opened once before the bundle is put in place. If a file is missing or cannot be
copied, nothing is written and the message names it. A picture that one of your models was already
without does not stop the export; the status line says how many there are.

The project you have open stays open, and stays unsaved if it was. This is what to hand to someone
else, or to archive.

## What AV Gen can open

Dropping a file on the window, or using **File ▸ Open...**, dispatches on the extension:

| Extension | What happens |
|---|---|
| `.gltf`, `.glb` | loaded as a scene |
| `.hdr` | loaded as an equirectangular environment map |
| `.json` | a `avgen-scene` document loads as a composition; anything else is tried as a project |
| `.wgsl`, `.isf` | added as a background shader layer |
| anything else | tried as audio |

The file dialogs filter as follows. Audio: `wav`, `flac`, `mp3`, `ogg`, `aif`, `aiff`. Scenes:
`glb`, `gltf`. Environments: `hdr`. Shaders: `wgsl`, `isf`. Every dialog also offers **All files**.

> [!WARNING]
> The environment loader accepts Radiance `.hdr` only. An `.exr` file is recognised by the asset
> browser as an environment but will be refused by the loader with *"is not an HDR (Radiance .hdr)
> image"*.

## Examples

**File ▸ Examples** lists the projects that ship with AV Gen in two submenus, **Live** and **Offline**.
**Offline** holds the projects made to be rendered, grouped by category — Showcase, Look development,
Performance, Lab, Weather and Benchmark. Hovering an entry shows its description. Nothing is hidden: an
entry whose files are not on this machine is greyed, and its tooltip names the missing files and, for a
generated scene such as THE RIFT, the command that makes them. An entry marked "(no audio)" opens without
its song (the owner's songs are not in the repository). The four
**Glowmere Density** entries under Performance are a deliberate ladder from a light scene to a
heavy one, with their measured frame times in the descriptions; they are the quickest way to see
what your machine does with a known workload.

**File ▸ Examples ▸ Live** lists the projects made to be played rather than rendered: Astral Forge Live, Digital
Mosh Live, the Sonic Abstract and Sonic VFX scenes, and Sonic Live. Opening one turns live input on; pick the
audio input and MIDI device in Show setup (the Perform workspace's **Set up the show**, or **View ▸ Show setup**). Each entry's description says what to play into it and which MIDI
controls it maps. Perform's set list lists the scenes you play; its Previous and Next buttons, PageUp and
PageDown step through the same list, and a MIDI program change n opens scene n. Show setup's **Target** holds the live picture to
30, 60, 90 or 120 fps.

A live scene's audio and MIDI reactions run whether or not the transport plays, but its camera (and in some scenes
the travel through the world) follows the timeline, which moves only while the transport plays. **Start projection**
starts the transport for a live scene and **Stop projection** stops it; a live scene keeps playing past the end of
its timeline (its camera paths loop), and switching scenes while playing keeps playing.

## Where the editor keeps its own files

In SDL's preferences directory for AV Gen:

| File | Holds |
|---|---|
| `recent.json` | the recent-projects list, up to ten entries |
| `editor-layout.ini` | the dock tree and window geometry (Dear ImGui's own format) |
| `editor-layout.json` | which panels are open |

A corrupt file in any of these is reported as a warning and ignored; the editor still starts, with
the layout it ships with.
