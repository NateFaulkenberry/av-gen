---
id: reference/keyboard-shortcuts
title: Keyboard Shortcuts
category: Reference
summary: Every key AV Gen binds: the Studio commands, the transport and the viewport tools.
order: 90
audience: expert
status: partial
tags: shortcuts, keys, keyboard, reference
keywords: keyboard shortcuts; what keys are there; hotkeys; key bindings; is there a shortcut for
related: reference/menus, audio/input, gaps/world-editor
features: subsystem.shortcuts
shortcuts: studio.settings, file.new-project, file.open-project, file.save-project, file.save-project-as, workspace.overview, workspace.create, workspace.inspect, workspace.render, workspace.advanced, view.go-to, view.perform, edit.redo-shift, edit.cut, edit.select-none, editor.gizmo-rotate, transport.play, transport.step-back, transport.step-forward, transport.return-to-start, transport.go-to-end, transport.previous-marker, transport.next-marker, transport.toggle-loop, edit.undo, edit.redo, edit.duplicate, edit.group, edit.copy, edit.paste, edit.select-all, editor.mode-select, editor.mode-place, editor.gizmo-move, editor.gizmo-scale, editor.toggle-space, edit.delete, edit.delete-back, edit.nudge-forward, edit.nudge-back, editor.frame-selection
---

# Keyboard Shortcuts

`Cmd` below is `Ctrl` on a keyboard without one: every handler accepts either.

## Studio

These are Studio's commands. Each is the same command its menu item runs, so a key shown in a menu is always a key
that works, and a command that cannot run now (nothing to undo, no project open) is greyed in the menu with the
reason, whichever way you reach it.

| Keys | Does |
|---|---|
| `Cmd+N` | new project |
| `Cmd+O` | open a project |
| `Cmd+S` | save the project (Save As when it has no path yet) |
| `Cmd+Shift+S` | save the project at a new path |
| `Cmd+,` | Settings, in any workspace |
| `Cmd+1` ... `Cmd+5` | Overview, Create, Inspect, Render, Advanced |
| `Cmd+K` | Go to Anything: commands, workspaces, recent projects and Help (`>` commands only, `?` Help only) |
| `Cmd+Shift+L` | enter or leave Perform; leaving stops playback and returns to the start |
| `Cmd+Shift+R` | in Perform, start or stop recording a take |
| `Cmd+Z` | undo the last edit, whoever made it, you or an agent |
| `Cmd+Shift+Z`, `Cmd+Y` | redo |
| `Cmd+X`, `Cmd+C`, `Cmd+V` | cut, copy, paste. In Create, `Cmd+V` also attaches a picture, or copied picture files, to your message |
| `Cmd+D` | duplicate in place |
| `Cmd+A`, `Cmd+Shift+A` | select every object, select none |
| `Delete` | delete the selection |

Opening audio, a glTF scene or an HDR environment is in the **File** menu and has no key: the single letters that
used to open them (`O`, `S`, `E`) are retired, because a single letter belongs to the viewport's tools.

## Transport

| Keys | Does |
|---|---|
| `Space` | play or pause |
| `Left`, `Right` | step one frame |
| `Shift` + `Left`/`Right` | step one beat |
| `Up`, `Down` | jump to the previous or next marker |
| `Return` | return to the start of the play range |
| `End` | go to the end of it |
| `L` | turn the loop on or off |
| `PageUp`, `PageDown` | the previous or next live scene, while live input runs or a live scene is open (ADR-1063) |

They are suppressed whenever a text field or another widget wants the keyboard. The transport keys repeat when held,
so holding `Left` walks the piece backwards frame by frame. `Left`/`Right` step a frame unless the world editor
consumed them to nudge a selection.

## Projection window (during a show)

A projection that opens on this screen takes the keyboard. While a show is on, these keys still reach the studio from it.

| Keys | Does |
|---|---|
| `PageUp`, `PageDown` | the previous or next scene |
| `Cmd+Shift+L` | enter or leave Perform |
| `Cmd+Shift+R` | start or stop recording a take |

The modifier keys on their own (`Ctrl`, `Shift`, `Cmd`) pass through too, so a chord that starts in the projection window still works. They are not shortcuts of their own.

## World editor (the viewport)

| Keys | Does |
|---|---|
| `Cmd+G`, `Cmd+Shift+G` | group, ungroup |
| `1` | Select mode |
| `B` | Place mode (the brush) |
| `2`, `3`, `4` | move, rotate, scale gizmo |
| `X` | toggle world / local axes |
| `Delete`, `Backspace` | delete the selection |
| `↑` `↓` `←` `→` | nudge by the snap step, or 0.1 m with no grid |
| `Shift` + arrows | nudge ten times as far |
| `F` | frame the selection |

The ones that act on a selection do nothing, and stay available to everything else, when nothing is selected.

See [The world editor](help://gaps/world-editor).

## Inspect (the viewport)

| Keys | Does |
|---|---|
| `W` `A` `S` `D` | fly forward, left, back, right (over the viewport only) |
| `Q`, `E` | fly down, up |
| `Shift`, `Alt` held | faster, slower |
| `H` | clean view: no names, icons or highlights, and clicks do not select |
| `Escape` | leave "Look through" a camera |

## Sequencer

| Keys | Does |
|---|---|
| `Cmd+Shift+F` | fold or unfold the picked group in the Sequence panel, or the selected track's group |

Everything else is a mouse gesture on the strip or a control in the inspector. See
[The sequencer](help://sequencer/overview) for the gestures.

## Panels

Panels are in the **Advanced** workspace (`Cmd+5`), toggled from **View**.
