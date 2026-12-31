---
id: shaders/words
title: Words Over the Picture
category: Shaders
summary: Put an artist's name, a title or a frame over any scene, and make it pulse or fade.
order: 62
tags: text, title, name, font, logo, frame, layer
keywords: dj name on screen; add text; put a title over the visuals; wordmark; font not installed; text pulse with the bass
related: shaders/overview, shaders/looks, modulation/midi-mapping
features: subsystem.words
---

# Words Over the Picture

Words and simple shapes are drawn over the finished picture, whatever the scene is. They show in
Perform, on the projection and in renders, and look the same at every resolution.

Ask the assistant, for example: *"Put NIGHT DRIVE at the bottom in Futura, small, and let it glow with
the bass."* It can set the font, size, place, colour, opacity, outline, glow, shadow and blend, and the
times between which the words show. Rectangles, ellipses and lines make frames, rules and plates.

## A logo or picture file

Choose Picture... under + Add Layer in the Composition panel, or ask the assistant to put a file of the project over the
picture. A PNG keeps its transparency and a JPEG has none. Its shape stays that of the file; size, place, rotation,
opacity, tint and blend are set as for words. The file is copied into the project, so it goes along with Save As and when the
project folder is zipped. If it goes missing, the panel says so, and Change... takes another file for the same layer.

Colours are read as sRGB. A file in another colour space, such as Display P3, can look less saturated than in other
apps, and the panel says when that is so: export it as sRGB for exact colours.

## Making them move

Every value is a parameter under `layers/` in the parameter list. Map one to a signal, a MIDI knob or
a timeline key as you would any other, or let a look picker fade the words in and out.

## Effects on the words

The assistant can write an effect for one layer of words, a shape or a picture file: slices that jump on the beat, a wave, an echo, a
glow that breathes. It changes only that layer, and stays sharp at every size. Its opacity is how much of the effect
shows: at 0 the words are plain. With several effects on the same words, a look picker can move from one to the next.

## Yours and the assistant's

Layers you make yourself stay as they are unless you ask the assistant to change them. Words that
belong to the sequence are changed there.

## Fonts

AV Gen uses the fonts installed on the Mac, and **System**, the font macOS itself is drawn with (San Francisco), in
every weight from thin to black. If a project asks for one that this Mac does not have, the
words are drawn with another and the assistant can tell you which.
