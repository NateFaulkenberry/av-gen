# ADR-3262: Grass goes down over two steps, not at each

Date: 2026-12-29. Goes on from ADR-3246 (the ground keeps what contacts leave in it).

## What was wrong

Grass in front of a walker went down as if at a low frame rate. A mark with `flatten` presses the grass well beyond the foot, here to 0.85 m, and
it arrived in the 0.12 s that a print under a foot takes. So a blade's tip went 14, 12 and 3 cm in three pictures, stood still until the next foot
landed, and went 3, 18 and 5 cm. At 60 pictures a second it was the same: some five that move, then ten that do not.

The cells of the contact map had no part in it: it is read between its samples, and a blade bends the same with the map and without it. Nor had
the push of the body itself, which is a function of where the body is.

## What is done

- What a step presses down goes down over 1.1 s, longer than two steps of a walk, so that one is still going when the next begins. The print itself
  still arrives in 0.12 s.
- Where the walker is, their own push has the grass down already, so nobody stands in upright grass. The mark keeps it there when they have gone.
- A thing that was put or fell somewhere pushes nothing else, so the grass under it goes down in 0.3 s.
- It is still a function of the log and the second: a play, a jump and a render from part-way agree. It costs nothing more.

Measured on the 190 blades beside one walk, at 30 pictures a second: the longest any stood still on its way down went from 0.17 s to 0.03 s, and
the fastest tip from 7.0 to 3.8 m/s (half of them from 4.5 to 1.3).

## Known

- A runner's steps are further apart in space, so their grass goes down behind them where only the mark reaches.
