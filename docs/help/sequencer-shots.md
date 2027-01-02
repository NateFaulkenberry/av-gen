---
id: sequencer/shots
title: Shots and Scene Cuts
category: Sequencer
summary: A shot is a span of time with a camera and a scene. What the camera can do, and how a cut works.
order: 41
tags: shot, camera, cut, transition, fade, scene slot, preset
keywords: how do i add a shot; cut between scenes; fade in; camera preset; how do i keyframe the camera; look at
related: sequencer/overview, sequencer/camera-direction, sequencer/timeline-automation
features: panel.sequence
---

# Shots and Scene Cuts

A **shot** is a span of time carrying a name, a start, a duration, a scene slot, a camera and two
transitions. Shots may not overlap.

## Scenes

A **slot** is a node in the scene a shot can cut to. Switching between slots is a change of
visibility, so every slot stays loaded and a cut costs nothing — there is no streaming and no
preloading.

The **Scenes** card of the inspector lists the slots, each with its name and the node it shows. One
whose node is not in the scene says so. **Scene** adds another.

A shot whose scene is `(inherit)` stays on whatever the shot before it was showing.

## The camera

**Kind**, on the **Camera** card, has four settings.

**As the shot before** leaves the camera alone.

**Move** uses a shot from the cinematic vocabulary. The presets in **Start from** fill it in —
`isometric`, `follow`, `wide`, `close`, `topDown`, `tracking`, `reveal` — and you then adjust:

| Control | Meaning |
|---|---|
| **Subject** | the point the move is composed around |
| **Its radius** | the subject's size; distances are in multiples of it |
| **Focal length** | the lens, 8 to 400 |
| **From, to** | start and end distance, in radii |
| **Steps** | how many keys the bake writes across the shot, 2 to 256 |

Choosing a preset keeps the **Look at** actor; everything else is replaced.

**Keys** is explicit keyframing. Each key has a time relative to the shot start, a position and
an aim. **Key from the picture** adds one at the play-head, taking the camera exactly where the
viewport has it — which is the practical way to author a move: fly the camera, key it, fly, key.

With any kind but **As the shot before** you can set a **Look at** actor, an **Eye height** and **How much**, and the
camera will aim at where that actor *is* at each moment rather than where it started.

## Transitions

**In** and **Out** are each **Cut**, **Fade in** or **Fade out**, with a duration when they are not a cut.
A fade is baked as keys on `scene/brightness`.

A cut is a millisecond wide: the last camera key of a shot that is cut away from lands 1 ms before
the boundary, so the next shot's first key is not merged with it.

## What a shot bakes into

| Target | When |
|---|---|
| `camera/mode` | a single step key at time 0, whenever any shot has a camera |
| `camera/position`, `camera/target` | per sample |
| `camera/lens/focalLength` | one key per shot — a focal length that slides through a shot is a zoom, and a zoom is something you ask for |
| `nodes/<node>/visible` | a step key per scene slot at every cut |
| `scene/brightness` | for fades |

The `camera/mode` key matters. In orbit mode the camera ignores position and target entirely, so a
sequence that did not switch it to free mode would bake perfect keys and move nothing.

Camera keys are baked with eased *values* and joined with `linear` interpolation, because handing
eased values to a smooth interpolator eases them twice.
