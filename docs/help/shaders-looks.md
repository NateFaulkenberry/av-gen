---
id: shaders/looks
title: Looks That Change by Themselves
category: Shaders
summary: A look picker chooses among layers, palettes and settings while a show runs, and does not repeat itself.
order: 61
tags: look, picker, variety, random, crossfade, favourite, hold, live
keywords: change the visuals automatically; never repeat; cycle through shaders; random look; crossfade between layers; favourite looks
related: shaders/overview, modulation/sources, modulation/midi-mapping
features: subsystem.look-pickers
---

# Looks That Change by Themselves

A **look picker** changes how a show looks while it runs. You say what may change, and it chooses.
Ask the assistant to make one, for example: *"Every eight bars, change between these six shader
layers and the five palettes, and don't repeat yourself."*

## What a look is

A picker has **slots**. A look is one choice for each slot:

- **Shader layers**: one of several, crossfaded from the one before.
- **Values**: one from a list for a setting, such as the palette.
- **A range**: a number between two others, such as how far a layer twists.

## It does not repeat

At each change the picker draws several looks and takes the one least like the recent ones. A look
from the last 24 (or as many as you ask for, up to 256) never comes back while there is one that
has not been shown. If there are fewer looks than that, they come round in a changing order, and
never the same one twice running.

## What changes it

Any signal that rises past a level (a phrase, a new section, a MIDI pad), a timer, a number of
bars, or a key on the timeline. A least time keeps a busy passage from flickering, and a change can
wait for the next beat or bar.

## In Perform

| Control | What it does |
|---|---|
| **Next** | Brings another look now |
| **Hold** | Stops the changes until you turn it off |
| **Lock** | Keeps one slot as it is while the others change |
| **Save favourite** | Keeps the look that shows, as a button to go back to it |
| **Reset memory** | Forgets which looks were shown |

Only **Save favourite** changes the project. All but that and **Reset memory** can be mapped to a
MIDI pad: the parameters are under `picker/` in the parameter list.

## With a song, and with a live input

**With a song** the looks belong to the song: playing it, scrubbing through it and rendering it show
the same ones at the same moments. Press **Next** (or any of the others) and the picker is yours: it
goes on from there until you move the playhead, and then the song's own looks are back. A signal
that only exists live, such as a MIDI pad, is not in a render.

**With a live input** the picker remembers the looks of your earlier shows with this project, so the
next evening does not start with the same ones. The memory is kept with AV Gen's settings, not in
the project.

A **take** keeps the looks you saw, and plays and renders them again.
