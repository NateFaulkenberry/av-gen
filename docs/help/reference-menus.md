---
id: reference/menus
title: Menu Reference
category: Reference
summary: Every entry in the menu bar, what it does, and when it is available.
order: 91
audience: expert
tags: menus, commands, reference, file, camera, view
keywords: what does this menu do; menu reference; file menu; camera menu; view menu; command list
related: reference/keyboard-shortcuts, start/projects, sequencer/camera-direction, start/interface
features: subsystem.commands
---

# Menu Reference

The menus are Studio's command registry: every item is a command, its key is the key that runs it, and an item that
cannot run now is greyed with the reason in its tooltip. Go to Anything (`Cmd+K`) lists the same commands.

## File

| Entry | Shortcut | Does |
|---|---|---|
| New Project | `Cmd+N` | |
| Open Project... | `Cmd+O` | |
| Open Recent ▸ | | up to ten; disabled when empty |
| Save Project | `Cmd+S` | save to the current path; Save As when it has none. Studio also saves the project by itself when a Create request ends, if it has a file and unsaved changes |
| Save Project As... | `Cmd+Shift+S` | |
| Export for Sharing... | | a copy of the project with the files it uses — see [Projects and files](help://start/projects) |
| Open Audio... | | load an audio file and cut the camera to it |
| Open Scene (glTF)... | | load a `.gltf` or `.glb` |
| Open Environment (HDR)... | | load an equirectangular Radiance map |
| Add Background Shader... | | a user shader behind the scene |
| Add Post Shader... | | a user shader as a post effect |
| Built-in Orb Scene | | the default scene, with its routes already wired |
| Save Scene As... | | write the current scene |
| Auto-director settings... | | open Edit on the camera's Direction rows: shot mode, timing, limits, song freedom, seed |
| Settings... | `Cmd+,` | how AV Gen looks and saves, the assistant and its accounts, the folders it may read, the live picture, and art programs, in any workspace |
| Exit | | close AV Gen, as `Cmd+Q` does; asks first when there are unsaved changes. Greyed during a show |

## Edit

Undo, Redo, Cut, Copy, Paste, Duplicate, Delete, Select All and Select None, with the keys in
[Keyboard Shortcuts](help://reference/keyboard-shortcuts). Undo and Redo name what they will do ("Undo Move 3
objects"), and take back edits made by an agent as well as yours: there is one history.

## Camera

| Entry | Does | Disabled when |
|---|---|---|
| Enable Auto-director | fold the track into sections and cut the camera between the world's heroes | there is no analyzed audio |
| Disable Auto-director | remove the camera's automation | the camera is not automated |
| Resume Director | give the camera back to the director, with the cut it had | the director has not been set aside |
| Add camera at the viewpoint | a new camera where the viewport looks (also in the outline's Cameras menu) | no project with a scene is open |
| Discard Director's Cut... | delete the cut, after asking; Resume Director cannot bring it back | there is no cut |

Both are explained in [Directing the camera](help://sequencer/camera-direction). Each shows its
reason in a tooltip while disabled, rather than being hidden — a menu item that is absent looks like
a feature that does not exist, and one that fails on click looks like a bug.

## View

| Entry | Shortcut | Does |
|---|---|---|
| Overview ... Advanced | `Cmd+1` ... `Cmd+5` | switch workspace |
| Perform | `Cmd+Shift+L` | performance mode (not in this build yet: greyed, with the reason) |
| Go to Anything... | `Cmd+K` | commands, workspaces, recent projects and Help |
| Notifications | | everything Studio has told you |
| Reset This Workspace | | rebuild this workspace's layout |
| *one entry per panel* | | the Advanced workspace's panels, generated from the panel registry; choosing one opens Advanced |
| Restore Default Layout | | rebuild the Advanced dock tree and reopen the panels it ships with |
| Save Layout Now | | write the dock trees and the open-panel set immediately |

## Help

Help Contents, How AV Gen Works, The Interface, Keyboard Shortcuts, Modulation Recipes, Troubleshooting and the
Performance Guide, each opening this documentation on its topic. What's New lists what changed in the
last versions, and a notice offers it the first time a newer version starts. About AV Gen shows the version, which the menu itself
already names, and Copy Details puts it on the clipboard for a report.

Check for Updates looks for a newer AV Gen at once. The downloaded app also looks by itself once a day, prepares a newer version in the
background and installs it when you quit; a notice says when it is ready, and Restart to Update does it right away and opens the same
project again. Nothing is prepared or installed during a show or while a second copy of AV Gen is open. Settings > General > Updates
switches it off. A copy you built yourself is updated with `avgen update` in Terminal.
