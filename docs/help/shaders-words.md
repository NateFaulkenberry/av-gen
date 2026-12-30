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

## Making them move

Every value is a parameter under `layers/` in the parameter list. Map one to a signal, a MIDI knob or
a timeline key as you would any other, or let a look picker fade the words in and out.

## Yours and the assistant's

Layers you make yourself stay as they are unless you ask the assistant to change them. Words that
belong to the sequence are changed there.

## Fonts

AV Gen uses the fonts installed on the Mac. If a project asks for one that this Mac does not have, the
words are drawn with another and the assistant can tell you which. Pictures, such as a logo in a PNG
file, cannot be put over the picture yet.
