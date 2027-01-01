---
name: character-performance
description: How the art agent makes a supplied two-legged character act - an original performance written as poses and beats, a clip from a motion library retargeted and changed, or both mixed - with character.inspect, motion.add, performance.build, performance.look, performance.check, performance.publish and performance.actor; also two to four characters who look at and touch each other, and faces with shapes. Every field of a performance, how to plan the acting, how to judge the pictures. Read before giving any person-shaped character a gesture, a reaction, a walk or an emotion.
---

# Character performance

Marker: AVGEN-SKILL character-performance

You describe the acting; Studio's own Blender scripts do the controls, the solving, the retargeting and the export. You write a
performance as data, never code. It works on any two-legged body with a skeleton, whatever its bones are called: robots,
aliens and suits as well as people. Four legs, wings or no skeleton: use the clip helpers of the rigged-models skill.

## The steps

1. `character.inspect {model, name}` once per model (a GLB). Look at the picture it returns. Note what the hands can `touch`,
   whether there are fingers, the face's `shapes`, and the notes. A model with fur or cards over its skin: name the meshes that are skin in `skin`, or its hands meet the fur. A wrong or missing part: call it again with `roles`. A note that a joint does not bend cleanly: compare the
   picture's elbows and knees; if they look right, go on.
2. Plan the acting on paper (below) before you write a number.
3. Only if a clip will help: find one, `motion.add` it with its source, licence and credit, and `character` to see it on yours. A
   library file holds many clips: call without `clip` and the message lists them. The answer has the clip's length (`seconds`) and pace.
4. `performance.build {character, name, performance}`. It makes a take and measures it.
5. `performance.look` with kind `poses`, then `outline`. Judge them (below). Change the performance and build again. Three to six
   takes is normal; the first take is a draft.
6. `performance.publish`, then `asset.import` (one of Studio's own tools) of the file it names.
7. `performance.actor {character, name, node, start, position, heading}` gives the exact sequence actor. The engine agent or the
   assistant puts it in the scene with `document.patch`; put its answer, or the call to make, in your report.

## Plan the acting first

Answer in a line each, and put the first in `why`:

- **What does the character want at this moment, and what changes?** "Happy" is not enough. "It has been holding the laugh in and
  loses it" is.
- **The beats**: two to five. Each is one clear change: notices, resists, gives in, recovers. Give each its own second.
- **The key pose of each beat**, readable as a black shape with no face. Push it further than real life.
- **What it does with its weight**: which foot carries it, when that changes, when it steps.

What makes a body look alive:

- **Prepare, do, settle.** Before a big move, a small one the other way (0.15 to 0.4 s). After it, let the head and hands arrive later
  and come to rest.
- **Uneven timing.** Fast changes and long holds. Moves of 0.2 to 0.5 s are sudden, 0.7 to 1.2 s are calm. Evenly spaced poses look
  like a machine.
- **Feet are part of the acting.** A character whose feet and hips never move looks bolted to the floor, however good its arms are.
  Every few seconds shift the `weight`, bend the knees (`hips` down), or take a step; step back from a shock, step in to insist.
- **Say what the feeling is about.** The same bent body can be tired, sad, afraid or ill. Fear looks at the thing and keeps away from it: eyes on it, weight on the
  far foot, a step back, hands between. Grief and disappointment have nothing to look at: the head goes last and lowest, the arms do nothing,
  everything is slow. Anger goes TOWARD it: chin and chest forward, weight on the near foot, fists, a stamp. Impatience is small and repeated:
  foot, head, a look, again. Joy opens upwards and is quick. Before you go on, name the feeling a stranger would confuse yours with, and add the
  one thing that rules it out.
- **A long hold still changes level.** Someone bent over laughing sinks, comes half up for air and goes down again. Give a hold
  over 1.5 s a second pose that is lower, higher or turned. Any hold over about 0.6 s with nothing in it looks like a shop dummy: let
  something small go on (the head sinks, a hand creeps nearer, a visible breath, a tremble).
  The opening counts: two seconds of standing before the first beat tell nothing. Fright that freezes still trembles.
- **Fear gets smaller after the first shock.** The start may be big; what follows is closed. Hands come near the body and stay between
  it and the thing, elbows in, head down between raised shoulders, knees soft, the trunk turned a little away while the head stays on
  the thing. Arms that stay high or wide read as waving, cheering or a greeting. Leave a gap between the hands and the head as wide as a hand,
  or the shape says headache.
- **Arms leave the outline.** A hand in front of the chest or belly disappears from the front, and an arm along the body
  disappears in profile. On a bulky or furry body especially, take the elbows out, raise a hand beside the head, lean the
  trunk so a gap opens.
- **What it carries is in the outline too.** Bent double under a pack or a big suit reads as a load, not as a feeling: keep the back nearer upright
  and let the head, the shoulders and the arms say it.
- **Not mirrored.** Both arms doing the same thing is weak, except when it is the point. Put one hand higher, one foot ahead, tilt
  the head.
- **The spine carries the feeling.** Curled forward and low: fear, grief, pain, laughter. Arched and high: pride, shock, joy.
  Twisted away: refusal. Start with `spine`, `hips` and `head`; add the hands after.

- **A hand never goes alone.** Leaving something it leaned on, the weight goes to the other side first, then the shoulder and elbow lead and
  the hand peels off last. Reaching, the eyes go first and the chest leans after. Arriving, the hand lands softly, the fingers settle and the body comes to
  rest after them. Studio adds this by itself to every pose that moves a hand and says nothing new of the body, more for a long reach than for a
  short one, and turns the head to a thing the hand goes to. Leave `spine`, `hips`, `weight`, `head` and `look` out of such a pose unless you want something
  particular: a changed number, however small, takes that part over. When the beat is about the
  move itself, write the body's part in poses of your own. For a robot, or a body frozen on purpose, say `"body": 0`.

A reference helps: name in `reference` what you are working from (a clip the person supplied, frames of it as pictures, a painting, a
known piece of physical comedy). From a video, note the second and the body of each key pose and write those; do not copy every frame.

## A performance

Lengths are metres on a body with legs 0.9 m long and are scaled to the character; a hand's `place` is in arm lengths; angles are
degrees. Left and right are the character's own. Three angles are always `[pitch, turn, lean]`: forward, to its left, to its left.

```json
{"seconds": 6, "why": "It hears its name called from behind and is not sure it wants to be found.",
 "poses": [
  {"at": 0, "say": "waiting, weight on one leg", "weight": 0.7, "spine": [4, 0, 0], "hands": {"L": {"on": "hip"}, "R": {"on": "side"}},
   "feet": {"L": {"out": 0.03, "turn": 10}, "R": {"out": 0.07, "turn": -14}}},
  {"at": 1.6, "say": "stops breathing", "takes": 0.2, "strike": true, "spine": [-4, 0, 0], "head": [-6, 0, 0], "shoulders": [10, 0]},
  {"at": 2.3, "say": "the head first", "takes": 0.4, "head": [0, 55, -5]},
  {"at": 3.0, "say": "then the body, a step round", "weight": -0.4, "hips": [0, 0, -0.05], "hips_turn": [0, 25, 0], "spine": [6, 20, 0],
   "hands": {"L": {"on": "front"}}, "feet": {"L": {"out": 0.05, "forward": -0.25, "turn": 45}}},
  {"at": 4.6, "say": "lets it go", "takes": 0.9, "weight": 0.5, "hips": [0, 0, 0], "spine": [10, 5, 0], "head": [12, 10, 0], "shoulders": [-4, 4],
   "hands": {"L": {"on": "side"}}}],
 "layers": [{"breath": [0, 6]}]}
```

`seconds` (up to 60) and `why` are needed. `reference`, `loop` (it repeats: end on the first pose) and `style` are optional.

**`poses`**: the first is at 0. Each is ARRIVED AT on its second. **What a pose does not mention stays as the pose before left it.**

| Field | |
|---|---|
| `at`, `say` | the second; your own words for the beat |
| `takes` | how long the move into it lasts (default 0.7). Until the move starts the last pose is held |
| `strike` | true for a sudden move that is meant (a shock, a slap): the measuring then allows a snap there |
| `lead` | seconds by which the head goes before the body (0 to 0.5): it notices, then turns |
| `weight` | -1 all on its right foot, 0 on both, 1 all on its left. The hips move over the foot by themselves |
| `hips` | `[left, forward, up]` from there. `[0, 0, -0.1]` bends the knees; a deep crouch is about -0.35 (on short legs, or with the hips going back too, that is a sit) |
| `hips_turn`, `spine`, `head` | angles. The spine's are for the whole trunk; the head's are on top of the trunk's. Bending over is `hips_turn` 30 and `spine` 40 with the hips going back (`forward` -0.15) |
| `look` | who or what the face is turned to, until another pose says otherwise: `"ahead"`, a place `[left, forward, up]` in metres from where it stands, or in a cast `"<character>"`, `"<character>.hand.L"`. The head follows it while either moves, and `head` is then added on top (a tilt). The eyes themselves do not move |
| `face` | how much of each of the face's `shapes`, 0 to 1: `{"Smile": 0.8}`. One that is not named stays as it was; take it back with 0. `face_takes` is how long the change lasts (default 0.25, never longer than from the pose before) |
| `shoulders` | `[up, forward]` degrees for both, or `{"L": [..], "R": [..]}` |
| `hands` | `{"L": ..., "R": ...}`, below |
| `body` | how much of a part the body has by itself in what the hands do, 0 to 1 (1 unless you say so); what the pose says of a part wins |
| `curl` | 0 open hand, 1 fist; or per side |
| `feet` | `{"L": {"out", "forward", "up", "turn", "pitch"}}` from where that foot rests. A foot steps to a new place by itself and lands on the pose's second. Give all of a foot's numbers each time: a foot is not added to. `turn` is to its left, so toes out is + for L and - for R |

**A hand** goes `on` a named place:

- on the body, found on this body's own skin: `knee`, `thigh`, `hip`, `belly`, `chest`, `chin`, `mouth`, `brow`, `head_side`, `head_back`. `"side": "R"` puts a
  left hand on the right knee. Check `touch` from the inspection: knees need a bent body. On the `hip`, long fingers point down the outside of the leg by themselves (`curl` 0 keeps them out of
  it); going there and leaving, give the hand a place out to the side on the way.
  A hand on a `thigh` or `knee` lies on its palm: thumb beside it, fingers straight. When the body sits, the fingers go forward along the leg and a little inward and the elbow hangs
  beside the body; leave `fingers`, `palm` and `elbow` out for that. `"along"`, 0 at the knee to 1 at the hip, says how far up the leg it lies.
- in the air: `side` (hanging), `front`, `offer` (palm up), `stop` (palm out), `point`, `wide`, `raised`.

or anywhere: `{"at": "shoulder", "place": [out, forward, up], "fingers": [0, 1, 0.3], "palm": [0, 0, -1]}`. `out` is away from the body's
middle on that hand's side, so both hands use the same signs. `at` is the landmark it is measured from: shoulder, hip, knee, head, chest, belly, root (add
`*` for the other side's). `fingers` is where the fingers point and `palm` where the palm looks, both as directions `[out, forward, up]` and square to each other (fists over the head:
`"fingers": [0, 0, 1], "palm": [0, 1, 0]`); give both or neither. A place longer than 1 is out of reach. `anchor` (root, hips, head,
chest, knee, thigh) is what the hand then rides on. `elbow` is the way the elbow points, also `[out, forward, up]`; left out, it is
low and outside, behind on an arm that hangs. Between two poses the forearm turns the way a forearm can, and a hand that goes from the hip to over the shoulder goes round in front.

**`clips`**: `{"clip": "<motion>", "at": 1, "until": 4}`: a clip from the project's motions, or `"own:<clip>"` for one the character came with. `at` and `until` are seconds of the performance, `from` is
the second of the clip it begins on, `speed` how fast it runs. A clip shorter than its
stretch starts again, as a walk or an idle should; one that travels goes on from where it is, and so does the clip after it. Each clip you use from a library is its own `motion.add` with its own name. `parts` takes only some of the
body: `arms`, `legs`, `head`, `torso`; the poses play the rest. `exaggerate` makes parts bigger or smaller: `{"arms": 1.4, "torso": 1.3}`. `smooth` takes the
shake off a filmed or captured clip without moving a beat: what goes to and fro faster than this many times a second goes (`"smooth": 6`, or by part, `{"legs": 4, "arms": 6}`; under 4 it
starts to eat the acting; a clip made by hand needs none). `"ground": true` takes out a filmed clip's drifting floor, so standing feet stand. `"clear": true` moves an arm that passes through the
body round it, the least that does (`"clear": true` beside `seconds` does so for the whole performance, posed hands too: a wide or furry body wants it). `parts` also takes one arm, `arm.L` or `arm.R`. `time` bends its
timing: `[[second here, second in the clip], ...]`; hold a moment by giving two seconds the same clip time. `influence` `[[second, 0 to 1], ...]` fades it. Clips lie over the poses and over
each other, later over earlier.

A clip read from a person's own video (the filmed-takes skill) takes `"filmed": true`: all of that together, and hands that bend no further than a wrist does (`"wrists": 65`; any
clip may have it). `"loop": 0.5` makes a clip that repeats run into its beginning over its last half second; `from` must be at least that far into it. `"air": [[2.1, 2.6, 0.25]]` takes the whole body off the ground from one second to another, that high in between.

**`path`**: where the body goes, `[{"at": 0}, {"at": 3, "forward": 2.5, "left": 0, "turn": 40}]`, from where it starts, in the character's own lengths like
everything else (above). `place` and `things` are in the scene's metres: to end at a place in the scene, divide the way there by the `unit` that `character.inspect` gives. With a walk clip put
`"pace": "path"` in the CLIP's entry (`{"clip": "walk", "at": 0, "until": 4, "pace": "path"}`), so the feet match the ground covered; leave out its `speed`. Without a clip the character steps by itself, which is right for shuffles, turns
and a few steps; for a real walk use a clip. A clip that travels needs no path: its own is used. Let the next clip begin 0.3 s before it ends (walk until 4.7, roar at 4.4): it takes over there. Poses alone would pull the body back to where it began.

**`layers`**, on top of everything: `{"breath": [from, to], "every": 3.4}` (nearly always; quicker when upset), `{"laugh": [from, to], "size": 1}` (several bursts of 0.6 to 1.8 s with gaps, never
one long one; `"kind": "held"` for one that is held in), `{"tremble": [from, to], "hz": 7}` (fear, cold, strain). `size` scales each (0 to 4).

**`style`**: `size` scales every angle of hips, spine and head (0.2 to 2). `spine_lag`, `head_lag`, `hand_lag` (seconds, 0 to 0.4) make a heavy or loose
body arrive later. `body` is that of a pose, for all of them. **`loose`**: `[{"bones": ["tail1", "tail2"], "hz": 2.5, "damping": 0.2}]` for antennae, tails, straps: they swing by themselves.

**A face** is late and uneven. The eyes and the mouth change on the beat the body reacts to, or just after it, not with every move; hold it through the beat
and let it go slowly (`face_takes` 0.6 to 1.5). A smile alone is a mask: raise the cheeks or narrow the eyes with it when there are shapes for that, and blink (a
blink's shape to 1 and back to 0 in two poses 0.1 s apart) when the thought changes. Most characters have no shapes, and a face is small in the picture: the body
must say it without one.

## Two or more together

`performance.build {name, cast: {"<character>": performance, ...}, place, meets}` makes one take for each, on one clock and one stage. Give all the performances the same `seconds`.

- `place`: `{"<character>": {"at": [x, z], "heading": 90, "scale": 1}}`, seen from above, in metres; heading 0 looks along +Z and 90 along +X, as in the scene. Use
  the scale each has in the scene.
- `meets`, for hands that touch: `{"clap": {"from": 2.3, "to": 2.43, "hands": ["ann.R", "bo.L"], "point": [x, y, z], "normal": [1, 0, 0], "fingers": [0, 1, 0], "push":
  [-0.05, 0, 0]}}`. `point` is where the palms meet on the stage (y is up), `normal` where the FIRST hand's palm looks (the other looks back at it), `fingers` where all
  fingers point, `push` how far the point is moved while they touch.
- In the poses, a hand in a meeting is `{"meet": "clap"}` in one pose at exactly `from` and in one at exactly `to`. `{"meet": "clap", "back": 0.4}` holds it that many arm
  lengths short of the point: the offer before, or the wind-up.

Studio then moves the two until their skins touch, and measures it on the skins as drawn: `meet` in the findings says how far apart, or one in the other, they are. When a
hand cannot get there, bring the two closer, move the point nearer the shorter one, or let it lean, rise or step in. Start with two arm lengths of the shorter one between them.

**A hand on a thing** (a wall, a table, a rock) is a meeting too, and then one character in the `cast` is enough. `things`: `{"wall": {"at": [x, z], "size": [wide, high, deep], "up": 0, "heading": 0}}`,
a box where the scene has the surface; the meeting's `hands` are `["ann.L", "wall"]`, `point` is on the surface and `normal` points INTO it. The hand lies still from `from` to `to` while the body
leans and ducks under it. On anything as broad as a hand it lies on its palm by itself, with the thumb beside it. Each hand has its own meeting; one a little later than the other, on and off, looks alive. Stand near: a hand rests with the elbow bent.
Measured: how far the hand is from the thing, in it, and how far it slid (`meet`), and whether the body goes into the thing anywhere (`through`). `performance.actor` says where the boxes are in the scene.
**A hand that rests is flat unless you say otherwise.** A fist (`curl` over 0.45), a hand on the `hip`, or `"flat": false` on that hand (leaning on fingertips, on an edge, on
knuckles) is taken as meant, and is no finding.
**Sitting down on the hands:** one meeting with the seat for each hand. Both begin while the hips still go down, once the arms are long enough to reach the seat, and end 0.4 s or more
after the hips are down and the breath is out. Then one hand goes to its leg, and the other 0.4 s later, each with `takes` of 0.7 or more.
**A reach is one movement.** To put a hand on a thing: a place on the way if an edge is in it, one pose over the thing (the meeting with `back` 0.2 to 0.3), then the meeting, each pose's `takes`
as long as the time since the pose before. Studio runs these together: the hand goes in one bow, passes over the thing without stopping, slows down onto it, and the body leans in and settles.
The same on the way back. Leave a gap between two of these poses only where the hand is meant to wait in the air. A reach looks like a machine when it stops and turns a corner, goes at one speed,
or the arm goes alone: look at `sequence` with `every` 0.0333. No measuring finds that for you.
Give it `"things": {"wall": "<the scene's node>"}` and the scene knows of each touch: a light, a sound or spores can answer it, and `contact.explain` says how near the hand came.
A thing it picks up is two meetings, on a thing where it lies and on one where it is put down (or handed over): name the same node for both and add
`"carry": ["<node>"]`, and it goes with the hand in between. The measuring leaves both boxes in place for the whole take (`through`), so take the hand away from them and not back through them.
To drop or throw it, leave out the second meeting and give `"release": {"<node>": {"at": 2.4}}`, the second of the take at which the hand lets go; with `"to": [x, y, z]` it is thrown there
(the scene-authoring skill has the rest). Act it: a throw winds back, the whole body turns into it, the hand opens while it is fastest, and the arm follows through. A dropped thing leaves an opening
hand, and the eyes go down after it.
A catch has to give with the weight, use the free hand, and the eyes follow the thing in: `look` at points along its flight from the top of it, reach up a little to meet it, and give the thing
`"gives": {"from": 2.6, "to": 2.85, "by": [x, y, z]}` (from the touch, along the way it came: 0.12 to 0.18 m in 0.2 to 0.3 s). It goes on by that much, fast at first and slowing to a stop, and every
hand that meets it goes along. The second hand has its own meeting on it, 0.05 to 0.1 s later. Dip the knees about 0.2 s after the touch and come up again; close the fingers over a few frames. Keep the neck and trunk out of the dip, or the face ends up on the thing: leave a clear gap that the camera can see. In the
scene only the hand that keeps the thing has `"carry": true` on its contact; the other's is a touch.

Acting for two: one leads and the other answers, 0.2 to 0.5 s later; never both on the same second except where they touch. **Whoever is acted on looks first**: at the
hand that comes, then at the face. Eyes meet before a touch and after it. The touch moves both, the lighter one more. While one acts, the other listens: small
and alive, turned toward it. Look at both with `"together": true`; `angle` goes round the stage, and 0 sees it from +Z. They hide each other from some sides: choose one where the
gap between them and the touch can be seen.

Publish the same take for each, then `performance.actor` for each with the SAME start, position, heading, scale and speed: those are the stage's, and each one's own place on it is added.
Each answer names the others in `partners`. The first hand's cue lists the contacts, so the scene records the second at which the hands met: `contact.explain` says whether they did.

## A clip from a library

Look in the project first (`references/`), then for free packs whose own page states the licence (rigged-models says where and how to fetch).
Then make it this character's: a raw clip is rarely the acting you planned. Cut it (`from`, `until`), bend its `time` so the
beat lands where you want it, `exaggerate` what matters, replace the arms or the head with your own poses through `parts`, and begin and end
on poses of your own. The motion's source, licence and credit go into your report.

## Judge the pictures

- `poses`: is each beat's idea clear from its one picture? Do elbows and knees bend the right way, do hands lie on the body and not
  in it?
- `outline` (the poses and the middle of long holds): say what the character feels from the black shapes alone, as if you had never seen the plan. If you cannot, the pose is
  too small or hidden: push the spine, take the arms out of the body, or turn the character. Look from the side it will be
  filmed from (`angle`; at 90 it faces the left of the picture). Then ask what ELSE it could be: tired for sad, cheering for frightened, dancing for angry. Mend the cell that says so.
- `sequence` (outlines, eight a second unless `every` says otherwise, numbered, 32 to a picture; ask again `from` the answer's `next`): the timing. Read it like a flick book. Does
  something hurry, stop, hesitate or shake where you meant it to? A feeling often lives here and not in any pose: a sad body starts late,
  moves slowly and gives up halfway; a frightened one is still, then too quick, then still again, and trembles. If every cell differs from
  the last by the same amount, the timing is flat. A tremble is about as fast as this and hides from it: look at half a second of it with
  `"every": 0.0667`. If the hands do not visibly differ from cell to cell there, raise its `size`.
- `motion` with `from` and `to` round a transition: is there a preparation, does anything pass through the body?
- Compare with the last take before you change more. One change at a time.

The measuring finds broken things: feet that slide, snaps, a joint that jumps in one frame (`jump`) or shakes (`shake`; a `tremble` layer is known to be meant), an arm in the body or a hand that goes through a leg on its way (`inside`), a hand that hangs behind its own leg or through it (`behind`), an arm that does what no arm can (`arm_turn`, `wrist`, `elbow`, `elbow_round`), two arms that part between two mirrored poses (`arms_part`), a head whose turning steps in one frame (`head_step`), a foot that stands over the floor (`hover`), stretched limbs, skin in the floor, hands that miss, a hand that rests on its thumb, its edge or its fingertips (`hand_rest`), a hand in the lap whose fingers point out from the leg (`hand_out`), a hand that leaves the seat before the body has sat down (`hand_early`), a face turned away from what it should `look` at. **A clean measurement
does not say the acting is good.** A note that a hand moved and nothing else did means a dead arm: leave the body out of that pose, or write its part. Mend a finding, or accept it by name when publishing only if it is meant or cannot be seen, and say so. A hand
that misses is too far away, or folded up against its own shoulder: move the trunk, or choose another place. A foot that slides under a clip: keep its `legs`, or use `path` with `pace`. A joint that turns too fast: give that move longer
(`takes`), bend an almost straight arm or leg a little before it, or fade a clip in and out with `influence`; `strike` excuses a turn only within 0.2 s of its pose; a snap inside a clip that is meant (a punch) is accepted by name when
you publish. A hand goes round its own leg by itself, off, over and down from above; if `inside` still names a leg, give the way more time, or a pose between with the hand higher and further out.
For `hand_rest` and `hand_out`, take your own `palm`, `fingers` and `elbow` away and let it lie by itself; `handsAtRest` in what was
measured lists every rest with the air under palm and fingers. An `arm_turn` or a `wrist` means the pose asks for a palm the arm cannot
show from there: turn `palm` or `fingers`, or give another `elbow`. A foot that jumps took a step in one frame: the source shuffled there, give the feet poses of their own or cut round it. A filmed clip that shakes wants
`smooth`, one that hovers `ground`, one whose arm goes through it `clear`, one with a hand bent back `wrists`. Then look at EVERY frame of each fast part (`sequence` with `every` 0.0333): spaced stills hide a one-frame fault, and a viewer sees it.

## In the scene

The published file holds the character with the clips it came with and every performance published so far, each a clip named as the
performance. The actor's cue draws the clip exactly as made (`"adjust": "final"`) and blends in; the path is in the actor's keys. Never
edit those keys to move a performance: ask `performance.actor` again with another position or heading. Leave the character's node without
other movement while it performs. Capture the scene at two or three of the beats.
