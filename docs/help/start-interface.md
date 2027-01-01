---
id: start/interface
title: The Interface
category: Getting Started
summary: The workspaces, the project bar, the status bar, Go to Anything, and the panels of the Advanced workspace.
order: 12
tags: interface, panels, layout, docking, status bar, menus
keywords: where is everything; how do i open a panel; what are the panels; i closed a panel by accident; the world fills the whole window
related: reference/panels, start/projects, troubleshooting/projects-and-assets
features: panel.world, panel.analysis
---

# The Interface

Studio is one window. Along the top: the menu bar, then the **project bar** (the project's name, with a dot when it
has unsaved changes; the workspace switcher; Go to Anything; the show indicator while a show runs; Perform). Along
the foot: the **status bar**. Between them, the current workspace.

## Workspaces

| Workspace | Keys | What it is for |
|---|---|---|
| Overview | `Cmd+1` | what the project is, what needs attention, the latest results |
| Create | `Cmd+2` | requests, iterations, results and notes with the agents |
| Inspect | `Cmd+3` | the scene outline, the editable inspector, layers, assets, stems, problems, history and the timeline |
| Render | `Cmd+4` | output settings, one jobs list and the project's outputs |
| Advanced | `Cmd+5` | every engineering panel, unchanged |

Each workspace keeps its own layout, so switching is instant and changes nothing in the project. **Perform**
(`Cmd+Shift+L`) is for a live show.

**Go to Anything** (`Cmd+K`) finds a command, a workspace, a recent project or a Help topic. Start with `>` for
commands only or `?` for Help only. A command that cannot run now is listed greyed, with the reason.

## Home

With no project open Studio shows Home: your projects, up to fifty, newest first. Press one to open it. Each has a small
picture of its newest result. Studio makes that picture while the project is open, so a project you have not opened for a
long time may have none yet.

A project that is not where it was stays on Home as **Not found in ...**. **Find it...** points to where it is now.
**Remove** takes it off Home and deletes nothing of the project.

**New project...** and **Open...** are at the top, with **Describe a world...**, which makes a project and starts with your
words. **Work without a project** opens Advanced with the built-in scene.

## Overview

| Section | What it holds |
|---|---|
| Latest results | the newest pictures and videos of the project; press one to see it in Create |
| Creative direction | five boxes the agents read. Text an agent wrote is a **Draft** until you press **Keep** or change it |
| What's in it | the scene, the music, the reactions, the lights and the timeline, and **Import into the project...** |
| Needs attention | what is missing or does nothing, with a button where AV Gen can put it right, and **Check this project** |
| Outside this project | files the project uses from other folders. **Import** copies one into the project |
| Approved | what you told the agents to leave as it is |

**Save** and **Describe a change...** are at the top of the page.

## The Advanced workspace's dockspace

Panels live in four regions: **left**, **right**, **bottom** and the **centre**. The centre belongs
to the world and nothing else can be docked there. Panels can be dragged between regions, torn off
to float, tabbed together and closed.

**View ▸ Restore Default Layout** rebuilds the arrangement the editor ships with and reopens the
default panels. **View ▸ Save Layout Now** writes the layout immediately; otherwise it is saved
periodically and on exit.

> [!NOTE]
> If you close the last panel in a side region, that region collapses and the world expands into
> the space. AV Gen notices this on the next launch and reopens one panel in each empty region,
> because a canvas that has eaten the whole window is almost never what was wanted. Within a single
> session the region stays empty if you emptied it deliberately.

## The panels

Every panel is listed in the **View** menu, with its one-line description as a tooltip. Five open
by default on the right and bottom; the rest you open when you need them.

| Panel | Region | What it holds |
|---|---|---|
| World Builder | left | recipe, **Generate world** and the job monitor |
| World | right | the world's list, one thing's values, states, direction, macros and debug draw |
| Composition | right | the 2D layers over the frame: text, shapes, timing and keys |
| Sequence | bottom | the piece in time: shots, scene cuts, character cues, lyrics and markers |
| Render | right | offline render settings, progress and the queue |
| Control | bottom | transport, audio response and performance |
| Analysis | bottom | bands, spectrum, onsets and the waveform |
| Modulation | bottom | routes, sources, presets, shaders, scene, timeline, control and outputs |
| Graph | bottom | the procedural graph editor |
| ImGui Demo | floating | the Dear ImGui widget gallery |

See [Panel reference](help://reference/panels) for what each one actually does.

## The menu bar

**File** opens and saves. **Edit** undoes and redoes, for you and the agents alike. **Camera** hands the camera to the
music and takes it back. **View** switches workspaces, opens Go to Anything and toggles the Advanced panels. See
[Menu reference](help://reference/menus).

## The status bar

One line across the foot of the window. Everything on it is a fact the engine reported:

| Field | Meaning |
|---|---|
| `Saved · rev N` / `Unsaved · rev N` | whether the project has changes since it was saved, and its revision |
| `SHOW · output` | a show is running (an output window, a share, live input or the transport), with its reasons |
| `GPU lock: ...` | during a show: whether Studio holds the machine's GPU lock, or which process it is waiting for |
| `Jobs N · ...` | renders in progress or waiting, from you, the assistant and the Render workspace; held and paused are states, not failures |
| `Agent: ...` | what an agent is doing |
| the playhead | in the transport bar's format |
| the bell | notifications, with the unread count |
| `N fps` | click for the frame time, CPU and GPU time, the canvas size (`W x H`, in pixels), draws and triangles, and the adapter |

When the window is narrow, the least important fields drop first.

> [!TIP]
> The canvas size (in the fps popover) is worth a second look. The editor renders the world at the canvas's size times
> the display's backing scale, so a window you think of as "1440x900" typically renders a canvas of
> about 2880x1166 — around 2.6 times the pixels of a 1440x900 benchmark. This is the single most
> common reason a scene feels slower in the editor than its published numbers suggest. See
> [What costs what](help://performance/what-costs-what).

## The authoring layer

The World panel and Inspect each carry a **Basics / More / Everything** choice, and it is one
choice: change it in either and the other follows. It filters which parameter groups the World panel's **Values** page and
Inspect's **Other values** list (Inspect's **All values** and its search always list everything). It starts on Everything:

- **Basics**: `macros/`, `scene/`, `env/`, `post/`, `camera/`, `root/`, `shader/`
- **More**: the above plus `procedural/`, `field/`, `spline/`, `sdf/`, `material/`,
  `particles/`, `nodes/`
- **Everything**: everything

This is the control that hides parameters. If a parameter you expect is missing, raise the layer.
