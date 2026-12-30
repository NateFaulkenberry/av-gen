---
id: troubleshooting/projects-and-assets
title: Projects and Assets
category: Troubleshooting
summary: Warnings on load, missing files, and edits that keep being undone.
order: 82
tags: troubleshooting, project, assets, relink, missing, layout
keywords: project wont open; missing file; asset not found; my scene edits keep getting overwritten; layout is broken; panel is gone
related: start/projects, modulation/presets-and-macros, start/interface
---

# Projects and Assets

## The project opened with warnings

Load is deliberately partial: a missing asset does not stop the rest of the document.

**`relinked audio: <old> -> <new>`** — the file had moved and AV Gen found it under the project's
folder by name, size and content hash. Saving will record the new path.

**`project: scene: <message>`** — the loader's own error for that asset. The project still loaded;
that one asset did not.

**`project version N is newer than supported version M`** — the file came from a later build. There
is no forward migration; open it with the build that wrote it.

Older files are upgraded in memory when opened, one version at a time, and the upgrade is logged.
The file on disk is only rewritten when you save.

## An edit in a scene file keeps being undone

A timeline **cue's preset** silently outranks whatever the scene file set for the same parameter.
AV Gen reports this on load: *"N cue preset(s) take over N value(s) the scene sets"*, and names the
paths. Either remove the paths from the preset or stop setting them in the scene. See
[Presets and macros](help://modulation/presets-and-macros).

## Export for Sharing failed

The message says why, and nothing has been written. The commonest is *"the project uses '<path>', which is missing"*: put the
file back, or take out what uses it, and export again.

## The project was renamed or moved while it was open

AV Gen goes on with the project where it is now, and says so. When the assistant, a recording or a show is
at work in it, AV Gen does that when they have finished; until then Save waits.

AV Gen does not go on with a project that was put in the Trash or deleted, that was moved to another disk, or
whose old name something else has now. It stops writing to it and says so. Your changes are safe: use **Save As**
to keep them in a new project, with the files the project uses. Or open the project where it is now: AV Gen
offers the changes that were not saved.

## A panel has vanished, or the world fills the whole window

Open it from the **View** menu.

If the world has expanded to fill the window with nothing beside it, a saved layout had every panel
in a region closed and the dock node collapsed. AV Gen detects this on the next launch, repairs it
and says so: *"a saved region was empty, so the canvas had taken its space; rebuilding the default
arrangement"*. **View ▸ Restore Default Layout** does the same thing immediately.

## The layout or recent-files list is corrupt

Reported as a warning; the editor starts anyway, arranged the way it ships. Refusing to start over
a preferences file would be a worse answer.

## An asset is not listed in Inspect

**Inspect > Assets** lists the assets the open project's asset roots resolve. If one is missing, check that its
file is under a root the project names, then press **Rescan** (it re-reads the roots). A file the project has never
referenced and that is outside every root is not listed.

## Text layers do not draw

AV Gen reports this at error level, once per layer, because a render whose type quietly changed is
a render whose determinism claim is false:

- *"asked for font '<name>' and this machine has no usable face; the layer will not draw"*
- *"asked for font '<name>' and got '<other>'; this machine does not have the requested face, so
  this render will not match one made where it is installed"*
