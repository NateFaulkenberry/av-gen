# ADR-3369: Occlusion belongs to the surface, not to the screen

## Context

Ambient occlusion (ADR-034) drew things that belong to the screen, not to the surface.

**Lines.** Fine horizontal and vertical lines on surfaces at a shallow angle stood still while the surface moved. The pass
runs at half resolution, where a pixel's centre is exactly on the corner between four depth texels, and it took one with
`floor(uv * size)`: the last bit of an interpolated uv decided. Whole rows and columns read a texel one off their
neighbours', and the normal rebuilt from two such depths was wrong by as much as the surface's whole slope.

**Dark patches.** The pass steps its samples along `(cos, sin)` over texels, whose y runs down, and integrated them in a
slice built from the same pair in view space, whose y runs up. An occluder below a point counted as one above it. Slopes
and the ground behind anything in the foreground were darkened for nothing, by an amount that depended on where they were
on the screen, so the patches changed as the camera passed. A floor in front of a wall got almost none of its real
occlusion. The fault is as old as the pass and was in every tier. At half resolution the lines' fault hid most of it, since
a wrong normal also raises the occluder threshold (ADR-1813); with the lines alone corrected, the patches appeared.

The full-resolution tier has the second fault too, so it is no reference for the first. The reference used here is the
world-space occlusion of the scene's own triangles, traced with Embree at the pass's radius and falloff. On four frames of
a cave, the share of points in the bottom fifth of the picture that were too dark by more than 0.15 was 3 to 4% before, 17
to 19% with only the lines corrected, and under 0.1% with both.

**Dark ground behind thin things.** With the side corrected, the ground seen past a railing went very dark. A depth buffer
has only the front of an occluder, and the pass took everything behind that front as solid, so a bar 6 cm thick covered
all the ground behind it. The wrong side had hidden this too. In a street scene the share of points too dark by more than
0.15 went from 2.9% to 9.2%.

Two smaller faults kept a plane from being white. At the frame's edge the missing neighbour's clamped read always won as
the closer one, which gave a wrong normal. And visibility was divided by the number of slices, but a few slices at one
rotation do not sum to one on a surface turned from the view, and the clamp kept only the losses.

## Decision

The slice is built from `(cos, -sin)`, the direction the samples really take in view space.

The pass works in full-resolution depth texels. The texel under an AO pixel comes from integer arithmetic, and every
position, the centre, its neighbours and each sample, is a texel's depth on the ray through that texel's own centre, as in
the shadow mask (ADR-087). The frame's edge uses the neighbour that exists. Visibility is divided by what the same slices
give with nothing in the way. The history pass moves the point that was read.

An occluder has a depth along the view ray: 0.6 of the sampling radius, and never more than 0.8 of its distance from the
point. Without the second limit the arc behind a near bar passes the point and covers most of its sky. Each sample covers
the arc from its front to its back, and each side of a slice keeps 32 equal shares of its visibility as bits, so arcs that
overlap count once. The falloff with distance decides whether a sample counts, against a dithered threshold, where it used
to weaken its horizon.

Both values were chosen against traced occlusion in six scenes. The table gives the share of points too dark by more than
0.15, then the share too light by more than 0.15, from a port of the shader run on the scenes' own depth and normals:

| Scene | Before, realtime | After, realtime | Before, offline | After, offline |
| --- | --- | --- | --- | --- |
| Cave, bottom fifth | 4.2%, 1.4% | 0.0%, 0.4% | 23.1%, 0.9% | 0.0%, 0.2% |
| Temple | 9.2%, 15.7% | 0.2%, 16.1% | 13.4%, 13.8% | 1.1%, 11.4% |
| Farm | 0.2%, 11.8% | 0.1%, 10.3% | 1.0%, 11.1% | 1.1%, 7.1% |
| Cathedral | 0.0%, 6.6% | 0.1%, 5.6% | 0.2%, 6.8% | 0.2%, 3.6% |
| Valley | 1.1%, 21.3% | 0.2%, 19.9% | 6.0%, 18.4% | 0.5%, 15.7% |
| Street | 2.9%, 18.3% | 0.4%, 18.6% | 12.7%, 13.5% | 4.0%, 13.7% |

A shallower occluder (0.3) darkened thin bars' ground no less and lost shade on the temple's columns. A depth that grew
with the occluder's run on the screen did no better than the two limits. A depth of the whole radius brought the dark
ground back.

The bent normal follows the clear part of each side. Its angle used to have the wrong sign about the view ray.

There is no switch and no per-scene value.

## Consequences

Every scene changes at every tier, renders included, and in both directions: false darkening goes from slopes and from
behind foreground objects, and a floor before a wall gets the darkening it lacked. A film rendered again will not match its
old frames.

The pass is still lighter than the traced value in many places, about as often as before. It cannot see the back of
anything: the temple's columns are shaded mostly by the hidden sides of their neighbours. Thin bars still darken the
ground behind them somewhat more than they should, most at the Offline tier's counts.

A plane is fully visible at any angle, size and tier. A corner that runs up the frame keeps its strength.

The pass still sees only what is on the screen. An occluder that leaves the picture stops counting, over the sampling
radius (96 pixels at most). On the same frames the loss at the edge against a picture 1.5 times as wide was 0.17 at most,
so no edge fade was added. Close to the camera, where the
sampling radius is wider than 96 pixels, the search is cut short, as before.
