# ADR-3340: A render job can render a take

Status: accepted (built)

## Decision

`render.start {take, range?, offsetMs?}`:

- The length defaults to the take's, counted from where the performance starts (ADR-3336). The job's snapshot carries the take's path and file hashes.
- History is always `play`. The take's audio is muxed into the video, mixed with the backing track the take's transport lines name.
- The output manifest records the take's hash and the offset.
- Sizes up to 4K use the existing render path. A missing or damaged take refuses the job and names it.
- A render is refused during a show, like any other.

The job reads the take's audio; the agent that asked for the job cannot (ADR-3336).

## As built

- `render.start {take: "<name>"}`, and Render... in Show setup's take list, which opens Render with the take chosen. With `take`, `range` is optional and counts from where the performance starts; `offsetMs` moves the take's sound earlier.
- The job plays the take from its first sample, so the count-in (and anything before a range) is rendered and discarded.
- A take sounds as the performance did. With a recorded input the sound is the take's main channels alone: the project's song was set aside while the input was open (ADR-3375). Without one it is the project's song, wherever the take's transport was playing it. Contact sounds are not in it.
- A take is rendered through the film's camera; a chosen camera or `--resume` is refused.
- The job's provenance names the take, the hashes of its header and events, and the offset. The audio file is not hashed.
