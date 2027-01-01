# ADR-3448: A result says Final or Preview, and why

Status: accepted. Amends ADR-2206 (what `final` means), ADR-2235 and ADR-3371.

## Context

A picture in the results panel can lack things the scene has: agents render quick stills without the frames before them, at a lower
quality or small. `final` was true for all of these, because it only meant "not the Draft view", and the record beside the picture did
not say that the frames before it had been skipped. A person could not tell a fault in the scene from one of the preview.

## Decision

**One answer, from facts.** `api::renderVerdict` reads a render's record and says Final, a Preview with its reasons, or nothing. Final is
the Full view, at least the project's render quality, the frames before it played where the scene needed them, and at least half the
project's render size each way. The record keeps the facts (`projectTier`, `projectSize`, `projectSamples`, `preRoll`, `missing`) and
never the answer, so the two cannot disagree. A job's result, `output.list` and the panel all ask it. `final` has this meaning
everywhere; it is null where it is not known yet or an older record does not say, and the panel then shows no label.

**The reason names what the scene has.** When the pre-roll is skipped the render job still works out how long it would have been, and
from what: the clouds, effects that use earlier frames, each particle system alive then, motion blur. Those words are `missing`. When
nothing needed it, the picture is the same and it is Final. A thing that settles by itself is dropped from `missingFrom`'s input, and
from nowhere else. A particle system is called by a plain word in its name (mist, rain, embers), else "particles".

A picture made to test something (a rehearsal, a shader check), an unfinished clip and a small copy are Previews.

**What goes to the person is Final.** Quick stills stay the agents' working default, because a full one can take several times as long.
A Preview's result carries `fullRender`, the call that makes it in full, and its summary says to use it before the person sees it.
`project.approve` records what the person said and notes when the picture was a Preview. The review set's pictures are at least half the
project's width.

**The same moment again.** `render.capture` and `render.start` take `sameAs`, an earlier render: they read its moment, camera and renderer
from its record and use the project's own size and quality. For one moment of a clip with a moving camera, the camera is held where it was
then. A fault seen in a Preview is looked at this way before it is reported or worked on.

Several pictures of one shot come from one `render.start` over it, which plays the frames before only once. There is no new cache.

## Consequences

- An old Draft picture is a Preview; most other old pictures have no label.
- A still more than ten minutes in is drawn from the last minute (ADR-3352). It counts as Final, and its warning stays.
- A Preview cannot be kept out of an assistant's written reply. The tools, the prompts and the label say what it is.
