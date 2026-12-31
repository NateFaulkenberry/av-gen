# ADR-3390: A shader layer has an opacity

Status: accepted

## Context

A project may hold many full-frame layers and show one or two. A background layer replaced whatever was under it, a post layer was on or off, and `enabled` is not a parameter, so nothing could fade a
layer: not a route, a knob, the timeline or an agent.

## Decision

Every background, post and late layer gets the parameter `shader/<layer>/opacity`, 0 to 1, default 1. A surface shader does not: `Surface.opacity` is the model's. A shader that declares an input of its
own called `opacity` keeps that path and that meaning, and its fade is `shader/<layer>/layerOpacity`; `shader.list` names the path.

- **At 1** the layer is drawn with the pipeline it had before, so the picture is the same to the bit.
- **Between**, the output pass is drawn by a second pipeline that blends with a constant: `mix(what is there, the layer, opacity)` in all four channels. What a layer writes in alpha was never a coverage
  and is not made one. A background layer blends over the background layers before it, so B rising over an A left at 1 does not dip. A post or late layer writes to another texture than it reads, so the
  picture it read is drawn first, texel for texel, and the layer over it in the same pass. The shader itself does not change.
- **At 0** (under 0.0001, because a smoothed fade never arrives) no pass of the layer runs.

**A layer with a persistent target starts over when it comes back from 0**: its history is black and its `sys.frameIndex` counts from 0. Keeping the old history would show a picture from minutes ago for
a moment, and what it showed would depend on when it was last on. The frame number is part of it: a feedback shader that seeds itself on frame 0 would otherwise never seed when it first appears at frame
1000. A layer never faded out is unchanged, and so is one switched off with `enabled`, which goes on from where it was.

**Nothing compiles in the frame that shows a layer.** In the live editor every pipeline of a layer, the blending one included, is begun in the background one frame after the layer compiled, not in the
same frame, where the pipelines being drawn with would wait behind them. A render and a test make them at first use, as before. The textures of a layer's named targets are still made when it is first
shown.

## Consequences

- During a crossfade both layers draw and both cost.
- The opacity is in the `shaders` block when it is not 1, so undoing a layer's removal brings it back.
- Two background layers both fading, A down while B comes up, do dip in the middle: the crossfade is the upper layer's fade alone.
