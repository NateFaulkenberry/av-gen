# ADR-3258: The contact work is closed

Date: 2026-12-27. Closes the plan in `docs/contact-interaction/03-plan.md`.

## What there is

| Part | Decisions |
|---|---|
| One log of what touched what, the same after a play, a jump and a render, with tools that answer questions about it | ADR-3230 to 3234, 3237 |
| Plants that bend and stand up again | ADR-3235 |
| Rules: glow, burst, ripple, signal, pulse, sound and mark, on named surfaces, for characters and crowds | ADR-3238, 3239, 3241 |
| Prints, dents, trails and worn ground | ADR-3246, 3247, 3252 |
| Hands on other characters and on things | ADR-3284, 3250 |
| Picking up, carrying, putting down, handing over, dropping, throwing, catching | ADR-3254, 3255, 3257 |
| The music's hits taken from contacts | ADR-3256 |
| Edits that keep what has happened | ADR-3242 to 3245, 3248, 3249, 3251 |
| Feet that stand where the ground is, and a first step that does not slide | ADR-3236, 3253 |

## Left out

Decided with the owner. These are not waiting for time.

| What | Why |
|---|---|
| Characters that work out a reach by themselves | The largest job for the fewest seconds on screen, and hand-made movement looks better than generated. A performance reaches, and the world answers it |
| Climbing over any shape | Needs a clip and a hold for every shape. A performance can climb one that is known |
| Full physics | State that builds up works against play = scrub = render. Dropped and thrown things take worked-out arcs. More than that waits for a library |
| Prints that really dent the ground's geometry | From a low camera under a low sun the shaded prints already read as pressed in |

## Postponed

| What | Until |
|---|---|
| Contact sounds in a live show | A live scene asks for them. Renders and Studio's playback have them |
| Glows lighting nearby objects | A shot needs it. A glow lights the ground it is on and, faintly, a character in it |
| Marks in the path-traced render mode | That mode is used for a piece with marks. It draws no glows, specks or rings either |

The tools' descriptions and the skills say these in plain words.

## Known, and not mended

**What is seen**
- A blade of a very wide plant under a thing that moves can be pulled into a sheet. Those of narrower plants no longer are (ADR-3259).
- On ground that floats, what a route adds to its lift is in a play and not after a jump (ADR-3260).
- Prints go from sharp to soft a few metres from the camera, where one map ends and the next begins.
- Feet that slide in their own clip slide out of their prints.
- Now and then a crowd's walker turns on the spot.
- The dust of a landing is as strong for a very hard one as for a hard one.
- A light inside an imported model stays behind when the model is carried or moved.
- Marks keep three storeys above one another apart, and no more.
- Stopping has no closing step (ADR-3253).
- Fingers do not close by themselves.

**Play, jump and edit**
- After a jump, animals that steer round each other can be up to 15 cm from where a play has them (ADR-3249).
- Single pixels at the edges of plants differ in the frames after an edit (ADR-3251). Cause unknown.
- What touched a moved thing is forgotten until the next jump. A thing moved during a show is looked for when the show is over (ADR-3251).
- The scale and turn of the scene's root are not noticed by contacts. A thing on a fader that never rests is found where it was when that began.
- The frames that a particle system is warmed up with do not see contact signals.

**What was not tried**
- A replay in a live window, on the window's own clock. The tests drive the live transport on a fixed step.
- A real show, on a stage.
- No test in the repository covers a body with longer legs than the lab's alien. It was measured by hand.
- The check of a performance keeps things where they lie for the whole take, but for one that is caught.

## A crowd for a whole song

200 walkers walked for 239 s at 30 frames a second, with a rule that marks and one that sends. Processor only, nothing drawn, on a machine busy
with other builds, so the times are an upper bound and not a budget.

- A frame's update took 2.0 ms in the middle at the start of the song and 3.4 ms at the end. The slowest 1 % took 25 to 43 ms, the worst 70 ms
  after the first frame.
- Marks levelled off at about 3,700 and never passed 3,808. The log held 0.06 MB. The process stayed between 156 and 220 MB and did not grow.
- Jumps to 60.5, 148.8 and 239 s gave the same bodies, marks, footfalls, hit envelope and light as the play. They took 3.2, 6.9 and 9.5 s.
