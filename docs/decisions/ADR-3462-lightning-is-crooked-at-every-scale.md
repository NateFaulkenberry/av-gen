# ADR-3462: lightning is crooked at every scale, and drawn as lines of light

Status: Accepted

## Context

A strike looked drawn with a ruler: long straight pieces with hard elbows, one even white tube, branches as straight and
nearly as bright as the channel. Measured on the generator at the default settings, four things caused it.

1. **The lean limit.** Every refinement could lean a stretch up to the same 35 degrees. The coarse ones took all of it,
   and a stretch at the limit can only be refined into a straight line. At Jaggedness 0.26, 95 % of the segments were at
   the limit, 81 % of the joints did not turn at all, and the longest straight run was 29 segments of 128. More
   Jaggedness made it straighter. Lowering detail with size on screen was not the cause: at 400 m tall and 450 m away
   the channel still had its 128 segments.
2. **The drawing.** The glow was one wide strip. A strip wider than its segments folds at a kink, so the glow skipped
   kinks and ran beside the channel as a smooth tube of one strength.
3. **The branches** kept about half the channel's width and brightness, and had their own long straight pieces.
4. **Clouds.** The bolt writes no depth, so the cloud composite painted cloud from far behind it over it. Against a
   cloudy sky it lost pieces, and ended in the air where the cloud began.

## Decision

- **Shape.** A refinement kinks a stretch in proportion to the stretch's own length, so the channel turns about as much
  at every scale, as measured channels do (a mean of some 17 degrees per joint for joints of 5 to 100 m). A coarse
  refinement may use half of the lean limit (37 degrees), each finer one more, so there is always room for the next
  kink. Kinks are uneven in size and place. A path still always advances, and turns less than 75 degrees at a joint
  (84 while an Arc is half-way between two shapes, so that it keeps its size).
- **Branches** leave 25 to 65 degrees wide and turn to follow the channel; a few long ones, many twigs, and branches of
  their own. They are hair-thin and dim and taper to nothing, and none passes the far end. The channel swells and thins.
- **Detail follows the camera both ways.** Up to three more refinements for a strike that is close, fewer for a far one.
  The extra detail takes at most half of the vertices that are left, so a close strike leaves room for others.
  A lower detail is still a prefix of a higher one.
- **Lines of light.** A ribbon strip can now be a set of straight pieces whose kernel, `(1 - d^2)^2` inside a radius,
  the shader integrates along each piece in closed form. Integrals add, so pieces that meet at any angle make one even
  line: no seam, fold or bead. The core and a glow of three sizes are drawn with it, in the same two strips as before.
- **Ends.** A strike from the sky comes out of nothing at its top, with a lens of light in the cloud there, and has a
  small bright bloom where it lands. With a Target there is no cloud end.
- **Time.** A stroke holds full strength for 1/24 s, so a film of 24 frames a second or more always shows its peak,
  then falls fast and then slowly. The leader is a faint thread with a bright tip. The restrike hardly lights the
  branches. The channel cools to the glow's colour and breaks into beads.
- **Two flashes.** A strike lights its channel at most twice: the return stroke and one restrike (Restrikes was 0 to
  4, and is 0 or 1). And all the lightning of a scene flashes at most twice in any second, whatever fires it. Every
  stroke of every Lightning goes into one list, and each gets a strength from the times of the strokes before it: 1
  for a flash, and a share of 0.09 for any other, which scales the bolt, its light, its shadows and the sky together.
  A stroke within 1/60 s of a flash is part of it, and the next flash is at least 0.1 s later. Each strike of a
  trigger fades by its own age, so a new one no longer blanks those still glowing. Taking a stroke when fewer than two
  were taken in the last second would need the whole history, so time is cut into blocks of 4 s, and the last second
  of each uses a stricter rule that needs none. It is a pure function of the events, the same played, scrubbed, live
  and offline.
- **Clouds.** With clouds in the frame the lines of light are drawn after the cloud composite, dimmed by the cloud's
  coverage where its distance is nearer than the light.

Arc, Electric Field and Discharge share the generator and the drawing, without the cloud end and the bloom.
Every parameter keeps its name. There is no switch back to the old look.

## Consequences

- A project that asked for two or more restrikes gets one. In a dense storm most strikes are faint.
- The limit is for Lightning. An Arc's flicker and a Discharge's flash are not in it.
- The same seed gives a different strike than before, and existing scenes change.
- A blended mesh (water, glass) in front of a strike under clouds no longer covers it: the strike is drawn after it.
- The cloud gives one distance per pixel, so a strike inside a cloud fades at that distance and not gradually.
- A Trail, and a Discharge's sparks, are still ordinary strips and still covered by cloud behind them.
- The strike lands at the Source's own height. It is not moved to the terrain.
- **Cost**, at 1920x1080 on an M2 Max, Realtime and High, a strike lit in every frame, old and new run A B B A. The pass
  over the clouds is 0.09 to 0.13 ms of GPU time, and only with clouds. The scene pass differed by less than the spread
  between two runs of the same build (up to a few ms on a shared machine), close or far. On the CPU, drawing a close
  strike is some 0.2 ms more per frame. A new strike's shape is made once, in under 1 ms.
