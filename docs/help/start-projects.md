---
id: start/projects
title: Projects and Files
category: Getting Started
summary: What a project holds, what it does not, and every file type AV Gen can open.
order: 14
tags: project, save, load, files, assets, share, export, live
keywords: how do i save my work; what is in a project file; where did my file go; can i move a project to another machine; what files can i open
related: audio/song-analysis, start/interface, rendering/offline-render, troubleshooting/projects-and-assets
features: command.file.save-project, command.file.export-for-sharing
---

# Projects and Files

A project is one item in Finder: `Name.avgen`. Double-click it to open it in AV Gen. New Project and Save As make one, and
everything the project uses can live inside it: right-click it and choose **Show Package Contents** to look. Projects kept in
ordinary folders open and save as before, where they are.

Inside, the **project file** is a single JSON document holding everything you authored: parameter values,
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

**A project saves overrides, not a snapshot**. A project's parameters are applied over its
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

## When the agents can't work in a project

The agents can work in the open project's folder, wherever it is, with three exceptions: the folder can't be changed, the project
was moved or deleted while it was open, or the folder is in a place AV Gen keeps agents out of. Create then says so above the
message box and **Send** is off. What you type stays. **Save a Copy...** saves the project somewhere else, and you can send at once.

If the project uses files that are outside its folder, a line says how many. You can still send. **Import into Project** brings
audio in.

## Export for Sharing

**File ▸ Export for Sharing...** makes a copy of the project to give to someone: one item, `Name.avgen`. Choose its name and
place. It holds what is open now, unsaved changes included; the project you have open stays open and is not changed.

**In the copy:** the project, its scene and settings, your MIDI mappings, what the agents wrote down about the look you
want, and every model, picture, sound and shader it uses. `credits.txt` and the `licences` folder say where those files came from.

**Never in it:** chats, pictures and films made on the way, notes and review pictures, earlier versions, reports, and files the
project does not use. AV Gen also takes the names of your folders out of everything it writes.

**Also include** adds three things. They are off each time:

| Box | What it adds |
|---|---|
| Blender and Houdini source files | the files the used models were made in, as they are. They can hold the names of folders on your Mac |
| Finished videos | the videos in the project's `renders` folder |
| Live recordings | the project's recorded takes. Their sound can hold a voice |

The sheet shows what goes in and how large it is. When a model's source file is not found, it says which.

The copy is made in the background: the status bar shows how far it is. Click there to see more or to stop it. AV Gen opens the
copy once to check it before it gets its name. If something goes wrong, or you stop it, nothing is left behind and what was there
before stays.

You can also ask the assistant for a copy to share. It goes beside the project as `Name (shared).avgen`, with the three boxes off
unless you ask for one.

## What AV Gen can open

Dropping a file on the window, or using **File ▸ Open...**, dispatches on the extension:

| Extension | What happens |
|---|---|
| `.avgen` | a project package: opened as a project |
| `.gltf`, `.glb` | loaded as a scene |
| `.hdr` | loaded as an equirectangular environment map |
| `.json` | a `avgen-scene` document loads as a composition; anything else is tried as a project |
| `.wgsl`, `.isf` | added as a background shader layer |
| anything else | tried as audio |

The file dialogs filter as follows. Audio: `wav`, `flac`, `mp3`, `ogg`, `aif`, `aiff`. Scenes:
`glb`, `gltf`. Environments: `hdr`. Shaders: `wgsl`, `isf`. Every dialog also offers **All files**.

> [!WARNING]
> The environment loader accepts Radiance `.hdr` only. An `.exr` file is recognized by the asset
> browser as an environment but will be refused by the loader with *"is not an HDR (Radiance .hdr)
> image"*.

## Live scenes

A live scene is a project made to be played with live audio and MIDI rather than rendered. Opening one turns live
input on; pick the sound input and MIDI device in Show setup (the Perform workspace's **Set up the show**, or
**View ▸ Show setup**). Perform's set list lists the scenes you play; its Previous and Next buttons, PageUp and
PageDown step through the same list, and a MIDI program change n opens scene n. Show setup's **Target** holds the
live picture to 30, 60, 90 or 120 fps.

A live scene's audio and MIDI reactions run whether or not the transport plays, but its camera (and in some scenes
the travel through the world) follows the timeline, which moves only while the transport plays. Every project opens
stopped at the start. **Go live** and **Start projection** start the transport for a live scene, and **Stop
projection** stops it; a live scene keeps playing past the end of its timeline (its camera paths loop), and switching
scenes while playing or projecting keeps playing.

**Start projection** first shows the AV Gen logo on black, for about four seconds or until the scene is ready. Then the
scene fades in, and the transport and a recording you asked for start with it. Perform shows how far it is. To have
black instead of the logo, turn off **Show the AV Gen logo** in Settings > Live picture.

## Where the editor keeps its own files

In SDL's preferences directory for AV Gen:

| File | Holds |
|---|---|
| `recent.json` | the recent-projects list, up to fifty entries |
| `project-pictures/` | the small pictures of your projects on Home |
| `editor-layout.ini` | the dock tree and window geometry (Dear ImGui's own format) |
| `editor-layout.json` | which panels are open |

A corrupt file in any of these is reported as a warning and ignored; the editor still starts, with
the layout it ships with.
