---
id: modulation/harmony-colours
title: Colours From the Chord
category: Modulation
summary: Lights, materials, fog and shader layers take their colours from the chord being played, on a wheel of twelve colours.
order: 37
tags: harmony, chord, colour, color, wheel, midi, notes, palette, synesthesia, root, third, fifth
keywords: colours follow the chord; color by note; colour wheel; map notes to colours; change colours with the harmony; chord detection; 12 colour wheel; colours flash when i play fast
related: modulation/midi-mapping, modulation/external-control, modulation/parameters, shaders/uniforms
features: subsystem.modulation
---

# Colours From the Chord

A project can take its colours from the harmony. A **colour wheel** has one colour for each of the twelve notes. AV Gen
finds the chord being played and picks three colours from the wheel: the chord's **root**, its **third** and its
**fifth**. Those go to whatever the project says: a light, a material, the fog, a shader layer's colour, or a role of the
project's palette.

Ask Claude to set it up, for example: "make the key light and the fog follow the chord I play, on a cool wheel". Claude can
use one of the wheels that come with AV Gen or make one with twelve colours of your own.

## Where the notes come from

- **Your keyboard**, while you hold a key. Live input can be on or off. No MIDI input is opened for it, so
  choose your device in the **MIDI** panel as usual.
- **The project's MIDI file**, while you hold nothing. Played, scrubbed and rendered, the song gives the same colours.
- **A recorded take**, when you play one back.

Chords are not found in sound. A song needs a MIDI file of its notes.

## How the chord is read

- Triads and sevenths are found in any inversion. The lowest note counts a little more.
- One note alone is taken as a root, with its major third and its fifth.
- Notes that make no clear chord change nothing: the colours stay on the last one.
- A quick run of single notes changes nothing either.
- When you let go, the colours stay, or go to a resting set after a time you choose.

## The controls

**Perform** always shows them, under the live input sliders. They are grey when the project has no harmony.

| Control | Does |
|---|---|
| **Colour wheel** | which wheel is used. The strip below shows its colours, with the chord's three outlined and the root heaviest |
| **Chord fade** | how long a change of chord takes |
| **Least hold** | the least time between two changes. Raise it when fast playing changes the colours too often |
| **Wheel fade** | how long it takes to move to another wheel |
| **Hold colours** | stay on the colours there are, whatever is played |

In **Edit**, the same values are in the group **harmony**, with one more: the seconds of silence before the
resting colours. There they are edits that you can undo. In Perform they are part of the performance: at the end of a show
AV Gen asks whether to keep them.

Each value is a parameter, `harmony/wheel` and so on, so a knob, a timeline track or a route can move it.

## Signals

| Signal | Holds |
|---|---|
| `chord.root` | the root, 0 (C) to 11 (B) |
| `chord.minor` | 1 for a minor chord |
| `chord.confidence` | 0 to 1: how well the notes make that chord |
| `chord.change` | an event when another chord is taken up |
| `harmony.root.r` and the like | the colours themselves: `root`, `third` and `fifth`, each `.r`, `.g` and `.b` |

What you play is never saved in the project. Only the wheels, the settings and what they colour are.
