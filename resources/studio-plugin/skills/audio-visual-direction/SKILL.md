---
name: audio-visual-direction
description: How to decide what a scene should do about its music - read the project's creative direction, pick the few musical moments worth answering, choose what stays still, turn that into a short plan, wire it and check it in frames. Read before planning or making audio-driven motion, light, cuts or effects for a scene.
---

# Deciding what the picture does with the music

Marker: AVGEN-SKILL audio-visual-direction

The audio-analysis sheet finds out what the music does. This one is about what the scene should do with it. The scene
has its own identity; music may bring it out and may not replace it. Most of what you find in the music gets no response
at all, and that is the work going well.

One small request ("make the lamp pulse with the kick") needs "Choose the signal", "Shape it" and "Check it" only.

## 1. Know the scene before the song

- `project.get_state`: the creative direction, when there is one. A text marked yours (the person's) is binding, and
  *Avoid* outranks everything the music suggests. A text marked draft is what an agent understood from them: work to it.
- If the direction is empty and the job is a whole scene, write it with `project.set_creative_direction` from what
  the scene and the request already say: a sentence or two each, and nothing you had to invent. Leave a field empty rather
  than fill it with something general. If a field is refused it is the person's own text: it changes only when they ask.
- `modulation.list` and `signal.list`: what already moves. Those responses are someone's choices. Build round them;
  replace one only when asked or when it breaks the direction, and say which.
- Before you remove a response, write down the activity it gives the picture: what appears, how many, how large, where
  in the frame, how often. Flicker in the light may go. The things that move and appear are the scene's richness, and
  each one you take away needs something in its place.
- `render.capture` one frame of a quiet passage. Name what the eye goes to first and what should stay calm.
- Capture the camera's view at the few biggest moments of the song too. A looping or drifting camera may be looking at
  nothing, or be inside something, exactly then.

If the direction and the music pull apart (a still, cold scene and a frantic track), the direction wins. Let the music
in through something the scene already has, small and close, rather than making the scene frantic.

## 2. Choose what to answer

Take the short reading the audio-analysis sheet ends with. For each moment or part in it, choose one:

- **answer it**: something changes with it, and a viewer would connect the two;
- **let it change the state**: the scene is different after this point (a section, a drop, a layer that enters for good);
- **answer it by holding still**: everything stops or thins while the music does something large. Often the strongest
  choice before a drop or in a silence;
- **leave it**: say so. Hats, fills, small swells and anything constant usually belong here.

Good reasons to answer something: it carries the song, it happens at a moment that matters, it has a natural counterpart
in the scene (a swell and a tide, a hit and a spark), or it returns, so that the viewer learns it. "The signal exists" is
not a reason.

Two limits keep a scene readable. They are starting points; break them on purpose, never by adding one more.

- **One lead response at a time**, which a viewer could name. At most two or three quiet ones under it.
- **One part, one job.** If the kick drives the light it does not also drive scale, fog and the camera. Five things on
  one signal read as one big pump.

A few slow responses, each tied to one part of the music, and one big change at the song's biggest moment do more for a
picture than many responses to the whole mix. Those all rise and fall together, look the same from start to end, and
turn the scene into a meter. Calm is not a fault: do not make the light busier because a passage looks quiet.

Calm light is not an empty picture. Keep the brightness of the whole frame steady and let many small things live in it:
things that appear, travel, overlap and fade, some of them near the camera. If the largest part of the frame has nothing
happening in it for half a minute, the plan is too thin.

- **Every main part can be seen.** Its response is clear at normal viewing size, where the eye already rests. A faint
  or distant one counts as missing.
  So does one that only changes the brightness of a background or the texture of a surface: it is easily missed. Give a
  main part a change of shape, position or size.
- **When one part rests, another carries the picture.** Go through the song section by section and name what is moving
  in each. No section may answer "nothing", unless holding still is the point there.

Leave room to grow. If the first chorus uses everything, the last has nowhere to go. Decide what the biggest moment
gets that nothing before it had, and keep that back. It must be unseen until then: more of something the viewer has
already watched does not feel bigger.

## 3. Match the scale of time

| In the music | In the scene |
|---|---|
| A hit (under a second) | A flash, a spark, a ripple, a small jolt of one thing. Quick up, slower down |
| A phrase or bar | A sway, a breath, one step in a cycle |
| A section | Light, colour, weather, density, how the camera behaves. Change over a second or more, or on a cut |
| The whole song | What has been revealed, how far the light has gone, where the camera has travelled |

A plan with only hits looks like a meter. A plan with only sections looks as if the sound were off. Most scenes want one
clear response at the section scale and one at the hit or phrase scale.

Slow music with no beat has no use for hits. Drive slow things from level, brightness and entries, over seconds.

## 4. Choose the signal

- The most specific source that means what you mean: the stem's own signal for a part, the mix's bands when there are no
  stems, a section for a state, a marker or a key on the timeline for one moment that happens once.
- `signal.list {query}` for the exact name, `parameter.search {query, modulatableOnly}` for the exact target. Never
  guess either.
- A signal that hardly changes over the song cannot show the song's shape. Many mixes stay at nearly one level from the
  first chorus to the last while the parts come and go: compare the sections before you drive anything slow from the
  mix's level, and use a part's level or the timeline when the mix is flat.
- A stem's `level` adjusts to that stem's own loudness, so a faint passage drives the picture as hard as a full one.
  Use the stem's `rms` when a louder part should look bigger, and `level` when it only has to stay visible.
- One important moment is not a signal's job. Place it: `sequence.add_marker` names it, and the change is made there on the
  timeline. A signal that happens to peak near the drop will also peak somewhere else.
- Things that should move but not with the music (leaves, haze, water, a flicker) get a source of their own with
  `signal.create_source`. Not every motion needs a sound; a scene that only moves when the music does looks dead between
  notes.
- `audio.set_feeds` changes what the whole project follows. The audio-analysis sheet says when that is right.

## 5. Shape it

A raw signal on a parameter nearly always looks nervous. In `modulation.create`'s `chain`:

- **Hits**: attack close to nothing, a decay long enough to see (a few tenths of a second; longer in a slow song). Use an
  event signal with an `envelope`, not a level, when each hit should look the same.
- **Levels**: smooth in both directions until it stops trembling. If you can see it shake, it is too fast.
- **Range**: decide the least and the most the target may be, by eye, then set gain, offset and clamp to stay inside.
  Some parameters have a hard top (lights do): a larger gain past it changes nothing, so check that the loud end moves.
  The quiet end must still be a good frame, and the loud end must not clip, blow out or leave the direction's palette.
- **Threshold, then size.** `gain` runs before `threshold`, so raising it raises what gets through: multiply a `gate`'s
  `thresholdLevel` by the same amount. `subtract` only works below a level of 1. For a large response to the top of a
  signal, keep the threshold within 0-1 and set the size with `remap`.
- **Silence is not zero.** A stem's bands (its bass, treble and the rest) are measured against the stem's own recent
  level, so they still read something when it stops. The stem's `level` and `rms` do read 0: use one of those, or put
  its `level` in `depthSource` so that the response closes when the part does.
- **A burst grows.** Particles or shapes that all appear in one frame read as a flat patch or a flash. Let the number
  climb over several frames, start them small, and give them room to spread. A burst never covers what it celebrates:
  start it behind or beside the main subject, or keep it thin enough to see through.
- **A lens or warp moves the whole picture.** An effect that bends the image on the screen shifts everything in it at
  once, so a small quick change is a jump. Change it slowly, and compare neighbouring frames while it changes.
- **Between hits it rests.** If it never returns, the viewer sees a wobble and not a response.
- A phase signal (the position within the beat) runs up and then jumps back to zero. On something that moves or shines
  steadily, that jump shows on every beat: use an event with an `envelope`, or shape the phase so that it ends where it began.
- Prefer `multiply` or a small `add` over `replace`, so the authored value is still in charge.
- Camera and large geometry: slow and small, or on a cut. Shaking the frame on every kick tires people in seconds.

### How often light may repeat

Music hits two to eight times a second. Large light cannot follow it: past about twice a second a viewer stops seeing hits
and sees lights flickering, however soft each rise is.

- **Large light** (a tenth of the picture or more): a second at least from one rise to the next; once a bar or a phrase is
  better. **Small light** (one lamp, one flower): up to twice a second. Three flashes a second over a quarter of the
  picture can harm some viewers: never.
- **For what is faster, use something else**: movement (a thing sways, turns, swells), texture (grain or shimmer in a
  surface), or many small things that answer in turn, one a hit. For how busy a passage is, use a level smoothed over
  seconds.
- **Count per object, not per route.** Bass on a thing's glow, loudness on its lamp and onsets on its edges are three calm
  routes and one flickering object. Give an object one response in light.
- Choose the hits: a `threshold` that only the strong ones pass, a bar or phrase event in place of the beat, or a wait
  (below).

### Making light travel

A wave is one light that moves, so only one may be on its way at a time. Places on one signal with growing delays are
not a wave when the hits come faster than the wave travels: with hits 0.25 s apart and places 0.25 s apart, every place
lights on every hit, all of them together.

1. **The gap** between hits: `audio.get_timeline` on the part, or 60 / tempo.
2. **The travel**: the step between neighbours times the number of steps. The eye follows a step of 0.15 to 0.5 s.
3. **The wait**: at least the travel plus one place's fade, and then a rest. Hits that come during it are ignored.
4. **The trigger**: a strong hit, or the event of each bar (`signal.list {query: "bar"}`). If the bar is longer than the wait, it needs no wait at all.

An example. Hits every 0.25 s; six places, 0.3 s apart: the travel is 1.5 s. A place fades in about a second, so the wait is
at least 2.5 s; 4 s leaves a rest. One route for each place, the same but for `delayMs`: 0, 300, 600, 900, 1200, 1500. The
third is `modulation.create {source: "response.low", chain: {delayMs: 600, threshold: "binary", thresholdLevel: 0.5, envelope: "peakhold", envelopeHoldMs: 200, envelopeFallPerSecond: 2, envelopeRefractoryMs: 4000, springHz: 2}}`.

- `envelopeRefractoryMs` is the wait. Give every place the same wait and threshold, or they pick different hits.
- Leave `attackMs` at 0 with it: a slow attack starts the envelope at the first faint moment of the hit, so some passes come out
  much fainter than others. `springHz` makes the rise soft instead.
- For a level that stays high (not an event), set `envelopeRearm` too, to 0.1 after a binary threshold: the envelope then
  waits until the signal has fallen below the threshold and rises again.
- `modulation.list` shows both back in the route's `chain`. A delay is at most 4000 ms.
- Leave dark between the places that are lit. A wave shows by what it has not reached yet.

### Through the whole piece

A response belongs to a place, and a camera that travels leaves it behind. For each section, name what answers and check
that it is in view then (`render.probe` with a `time` and the `node`). Give each place the camera visits its own
answer, or use something that comes along: the air, the water, what grows near the path. One rich half minute and a minute
in which nothing answers is a plan that stopped.

### What the scene's own touches can do

The scene can also answer what happens in it: a step, a hand on a thing, a landing, a body going through plants. Use it
when the direction says the world is alive, enchanted or watchful, or when something should notice a character.

- Let the direction choose the answer. Quiet: a faint glow underfoot, a few slow spores. Bold: a warm trail that stays,
  petals. A dry or realistic scene may want only dust and prints.
- `contact.set_rule` says what answers; the scene-authoring sheet has its settings. For something larger than the spot that
  was touched, give the rule a signal and connect that with `modulation.create` to a slow part of the world: a sky, a
  mist, a distant glow, with a rise of a second or more and a longer fall. Two scenes with the same steps should not look
  alike.
- Nothing flashes on every touch. A walker takes two steps a second, so light on each step flickers. Let light rise and
  fall over a second or more, answer a rare touch rather than each step, and let movement and small things carry the rest.
- It counts as a response in the plan. Do not answer the same moment with the music and with a touch.
- `contact.responses` lists what answered and when, and why something did not.

## 6. Write the plan first

For anything beyond one response, write this before you change the project, and keep it this short:

1. **The idea**: one sentence that joins this song to this scene. If it would fit any song, find a better one.
2. **The arc**: for each section, what the scene is like and what changed since the last.
3. **The responses**, one line each: *what in the music* (with its source) -> *what in the scene* (with its parameter)
   -> *how it moves* (time scale, smallest and largest) -> *why this one*.
4. **The moments**: time, what happens in the picture, and how it is placed.
5. **Left alone**: what you heard and chose not to answer, and what must stay still.

Test it before building: cover the "music" column. Is each remaining picture idea something this scene would do anyway?
If not, it belongs to a different scene. Then take away one response. If nothing is lost, leave it out.

An example of the difference. For a slow song over a still harbour at night, "bass -> brightness, hats -> particles,
snare -> camera shake" could go on any scene. "The lamp on the quay brightens a little with each piano phrase; when the
strings enter at 1:40 the fog lifts and stays lifted; nothing answers the brushes" could not.

## 7. Build it in small steps

Wire the lead response, check it, then add the next. Give the engine work exact names, ranges and times, so that
nothing has to be guessed again. When you remove an idea, remove its route and its source too. Leave nothing connected
to nothing: `modulation.list` shows whether each route is bound.

## 8. Check it

You cannot watch it play. These checks catch most of what goes wrong.

If the project has no audio of its own (no song, stems or live input the person set up), never import any to check
with. Wire what was asked, say that there is nothing to test it against, and ask for the song or offer to check once
there is one.

- `render.capture {history: "play"}` in the quietest passage, the loudest, and just before and just after each planned
  moment. The before and after must differ in the way you planned; the quiet frame must be good on its own.
- Read what your responses do over the whole song before you render any of it: `sequencer.set_playhead` to 0, then
  `transport.step` a second or less at a time, with `parameter.get` on what you drive. It plays every frame without
  drawing, so a whole song takes seconds. Look for a value that sits at an end, never moves, or moves in silence. Where
  stepping is not offered, look at more frames instead.
- If you moved the camera or changed its path: a frame every few seconds along the whole path. A small sideways change
  can take it through a column, and the picture is then black for seconds between two good moments.
- The same moment twice in the song, once in each chorus: is the second one bigger, if you meant it to be?
- Before you finish, render the planned biggest moment and the two next strongest passages at the same settings and
  compare them. The biggest must clearly win on how much of the picture changes, not only contain something new. If it
  doesn't, hold the others back or enlarge it. `pictureChange` in the result of `render.start` ranks the passages of a
  render by how much moves in them. It ranks only within one render, so render one range that holds them all, or the
  whole song small. It does not see beauty or meaning: look at the frames of the top ones too.
- For a response to hits: two frames a few tenths of a second apart, on a hit and between two. If you cannot see the
  difference, a viewer cannot either. Make it larger or drop it.
- Find each main part's response in a rendered clip at its final size, without zooming in. Thin shapes far away, or seen
  at a low angle, break into dots: bring them nearer, or make them thicker or larger.
- Compare with the scene as it was, the same moments side by side and moving. Flicker should be lower. The amount
  happening should not be: count what moves in each, in every section. If yours is emptier, go back to the list of what
  you removed.
- Measure the flicker. The result of `render.start` has `lightSteps`: how much the brightness of the whole frame jumps
  from one frame to the next, on a scale of 255 (`median`, `p99`, `max`, how many are over 4, and the five largest with
  their times in the song). Render the same clip of the scene as it was and compare the two. A cut or a planned flash
  is a large step too: check each listed time against your own plan, and look at the frames of any you did not plan.
  Aim for a `p99` under 1; above 2 the light is restless, unless the steps are your own cuts. A low number says that no
  single step is large, not that the picture is good: an empty frame scores 0, and light that swells and fades four times
  a second scores low too.
- **Measure how often the light repeats.** `lightRepeats` in the same result: the share of the picture that brightens and
  dims twice a second or more. Aim for 10% or less. Above 20% it reads as flashing: the result's summary says FLASHING, it is
  in the warnings, and `over` gives the times. Do not show such a clip as finished. Go back to "How often light may repeat".
  The only good reasons to leave it are a camera that flies fast past bright things, and a storm the person asked for.
- **For anything meant to travel**, call `footage.look {file, from, to, light, areas}` on the clip, over a stretch where the
  camera is nearly still: `areas` are the places in the order in which they should light. The verdict must be "in turn".
  "together" means that they flash as one: the wait is too short, or the steps are too small. Read the picture it makes
  too, with the seconds from left to right: a wave is a slanted line, flashing is upright stripes.
- **Check the whole piece**, not its best stretch: render it small from start to end, and look at the light over time in
  one `footage.look {file, light}`. Long stretches without any change are sections that nobody answers.
- `pictureChange` in the same result also lists the largest changes in one frame, as a share of the picture. Look at the
  frames of any that is not a cut you planned: over about 15% at once reads as a jump.
- Stills hide jitter. If you can render a short clip, do it for the busiest moment and look at its frames one after
  another: things should move on evenly, and nothing should jump, shake or flicker between two frames.
- Go through each big moment frame by frame, from just before it until it settles. A still a second later looks fine
  while the change itself was one ugly frame. Look for a patch that arrives at once, a subject that disappears behind
  its own effect, and spots of a colour that belongs to nothing in the scene.
- Keep the main subject whole in the frame through every camera move, unless the crop is meant. `render.probe` with a
  `time` and the `node` gives its rectangle: left and top under 0, or right and bottom over 1, is a cut.
- Read a frame against *Avoid*, word by word.
- Look for the usual failures: everything moves at once; the frame is empty; the picture pumps; the drop looks like the
  verse; the palette has left the direction; one part is answered three times.

Say what you checked at which times, and what you could not. Give the light steps you measured, over which times; if you
rendered no clip, say that flicker was not measured, and never that there is none. You judged stills and numbers, not
motion, so ask the person to play the two or three places where motion matters most.

## When you are done

Tell the person the idea in one sentence, what answers what, what you left alone on purpose, and where to look first.
Then stop: do not add responses to look thorough.
