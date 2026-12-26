---
name: filmed-takes
description: How the art agent turns a video of a person acting into performances for a character - look at the footage, match its parts to what the person says it contains, read each chosen clip, clean it, put hand-made hands and a face on top, and show the take and the character side by side - with footage.look, footage.split, footage.read, footage.compare, motion.add and performance.build. Read when the person attaches a video of somebody moving, or asks how to film an action for a character.
---

# Filmed takes

Marker: AVGEN-SKILL filmed-takes

The person acts something on camera, attaches the video and says in their own words what is in it. You find those actions, read the body's motion
from each and make it the character's. This goes with character-performance, which has every field of a performance.

A take is a very good first draft, not a finished performance. It has real weight and timing that is hard to write by hand; it has no fingers, no face,
shaky feet and hands the camera could not see. Say what you improved and what is still weak.

## The steps

1. `footage.look {file}`: the whole video on one sheet. Read it. The answer also says whether filmed takes can be read here (`reader`). When it is not set
   up, say so at once: the person sets it up in Settings > Filmed takes and agrees to its licences there. You cannot, and there is no way round it. Finding the
   actions still works, so do that much and say what is ready to be read.
2. `footage.split {file}`: the parts in which the person moves or rests, with a numbered sheet of each. It knows nothing about what an action is. Its `tell` lists what the
   person should hear about the footage: a second person, a camera that moves, a jump, hands that rest on the floor or on the body. Pass on those of the parts you use, in plain words, with what you will do about it.
3. **Match.** Go through the person's description action by action and find its parts. Look closer with `footage.look` over a few seconds (`from`, `to`, `count` 24)
   wherever two parts could be the same thing. `movesLike` lists parts that move alike: usually several tries at one action. People leave out what they think is
   obvious: walking to the mark, looking at the phone, starting again.
   - Several tries: take the best one, and say which and why ("the second of three: the first is cut off at the feet"). Best is the most readable acting with
     feet and hands in the picture, a still moment before and after, and nothing in `problems`.
   - Ask only when you really cannot tell which part is meant, or something described is not there. Do all the others first, and ask with the times and what you see at each.
   - Something in the video nobody described: mention it, do not read it.
4. Choose where each clip begins and ends: on a still moment, 0.3 to 0.5 s before the action starts and after it ends. Use `startsCalm`, `endsCalm` and `pauses`. A
   part with `problems` often has a `bestPart` without them. Read a little more than you need: a clip can be cut later without reading it again.
5. **Tell the person before you read**: which parts, what each is, and how long it will take. The answer of `footage.split` has the time measured here
   (`secondsPerSecondOfFootage`, about a minute for each second until it has been measured). Read only what was asked for.
6. `footage.read {file, clips: [{name, from, to}, ...]}`: all the clips in one call. `job.wait` it as often as needed. Its answer has each clip's file, and `failed` with
   the reasons.
7. `motion.add` each `motion.bvh`: its source is "filmed by the person", its licence and credit what the person says, or "their own footage".
8. `performance.build` with the clip and `"filmed": true` (below), then judge it as character-performance says.
9. Add what the camera could not see, by hand.
10. `performance.look` with kind `film`, then `footage.compare`: the take and the character side by side, in step. The person sees it in Results. Publish what holds up.

## Cleaning a clip

`{"clip": "laugh", "at": 0, "until": 6.2, "from": 0.4, "filmed": true}` turns on what nearly every filmed clip needs:

- **smooth**, less where a part moves fast, so the shake goes and a clap keeps its edge. Still shaking: give your own, `"smooth": {"legs": 3, "arms": 4.5}`. Acting gone soft: raise it to 7.
- **ground**: takes out the drifting floor. Feet that stand are then held where they stand, always.
- **wrists**: 65 degrees at most between hand and forearm. A camera guesses at a hand turned away from it, and guesses one bent back. For a hand that leans on a table, `"wrists": 85`.
- **clear**: an arm that goes through the body is moved round it, and a hand that hangs behind the leg of a thicker body is brought beside it.

Any of them can be set apart: `"clear": false`, `"wrists": 45`. After that:

- **Begin and end on poses that other clips can join.** Write the character's usual stance as the first and the last pose and fade the clip with `influence`: `[[0, 0], [0.35, 1], [5.8, 1], [6.2, 0]]`. To
  go straight on into another clip, let that one begin 0.3 s before this one ends. Fade only while the person stands still, or feet slide.
- **A loop** (an idle, a listening stance, looking about): `"loop": 0.6` makes the last 0.6 s run into the beginning, with `"loop": true` beside `seconds` as well. `from` must be at
  least that far into the clip. Choose two moments with the feet in the same places, and the same foot carrying the weight.
- **Timing**: a take is often slower than the character should be. `time` tightens the pauses and leaves the actions.
- **A jump** is read as the body's shape in a jump, with the feet still on the floor. `footage.split` finds it by itself: `jumps` of a part has take-off, landing and height, in seconds of the video. Set
  it without being told, after you checked those seconds with `footage.look`; a small hop is not found, so look for one where the description says so:
  `"air": [[2.10, 2.55, 0.2]]`, in seconds of the performance and lengths of the character. A jump of 0.45 s is about 0.25 high; one of 0.3 s, 0.1.
- **Size**: a big or masked character needs more: `"exaggerate": {"arms": 1.2, "torso": 1.2}`. The face carried half of the filmed acting, and the body has to say it now.

**Hands and face by hand.** `hands` of a part says where a hand seems to rest on something; one flat picture can be wrong about it, so look. Take the arms from the poses where the hands matter (hands on the knees, a chin that is touched, a phone that is held; another body is another length, so a filmed hand
misses or goes in, and `clear` cannot know that it should touch): the clip for the rest of the body with `parts`, or a second copy of the
clip for `arm.R` whose `influence` goes to 0 while a posed hand is `on` the chin. `curl` closes the fingers. For a face with `shapes`, look at the footage at the beats (`footage.look`) and write
`face` on the seconds it changes. **A hand that rests on the person's body goes `on` the same part of
the character's**, for as long as it rests there: hands on hips are `"on": "hip"` for both hands, whatever the clip gives. The filmed wrist is right for the person's hand and not for one with longer fingers, which then lie
across the front of the body. Nothing measures that, so look at every place where a hand rests.

## Judge it

- `performance.check` finds what is broken: `foot_slide`, `shake`, `jump`, `wrist`, `inside`, `behind`, `hover`. Mend each; `ground`, `smooth`, `wrists` and `clear` are the first things to try.
- Then look at every frame of the fast parts (`sequence` with `every` 0.0333) and at the take beside it. A film can measure clean and still look like somebody wading: feet
  that shuffle, hands that float, a head that never quite looks at anything.
- A clip that needs more than two rounds of mending is often quicker made by hand: use the take as the `reference`, note the second of each key pose and write the poses. Say that you did.

## When a take cannot be used

Say it plainly, with the reason and the second, and what to do differently. Do not hand over a bad clip as a good one. Reasons: the feet or the head leave the picture; furniture
or another person is in front; two people; the camera moves; the body is turned away through the part that matters; loose clothes hide the legs; it is too dark or too blurred.

**How to film it** (give the person the lines that matter to them):

- One person, the whole body from above the head to below the feet, all the time, with room for raised arms and for every step.
- The camera still, on a stand or a shelf, at about chest height, three or four metres away. No zoom.
- Facing the camera or a little to the side. An action that turns away: film it from the side as well.
- Good light, clothes that stand out from the wall behind, sleeves and legs that show the elbows and knees.
- Stand still for two seconds before and after each action. Leave a clear rest between two of them. Two or three tries of each are welcome.
- Any phone will do. A higher frame rate helps with quick moves; slow motion does not: the action has to be at its real speed.
- Act it bigger than feels right. No fingers and no face are read, so say it with the shoulders, the trunk and the feet.
