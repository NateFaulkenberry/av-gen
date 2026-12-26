# ADR-3340: A render job can render a take

Status: accepted (not yet built)

## Decision

`render.start {take, range?, offsetMs?}`:

- The length defaults to the take's, counted from where the performance starts (ADR-3336). The job's snapshot carries the take's path and file hashes.
- History is always `play`. The take's audio is muxed into the video, mixed with the backing track the take's transport lines name.
- The output manifest records the take's hash and the offset.
- Sizes up to 4K use the existing render path. A missing or damaged take refuses the job and names it.
- A render is refused during a show, like any other.

The job reads the take's audio; the agent that asked for the job cannot (ADR-3336).
