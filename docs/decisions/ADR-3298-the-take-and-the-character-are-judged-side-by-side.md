# ADR-3298: The take and the character are judged side by side

Status: accepted

## Context

Whether a character does what the person did is seen at once when both play in step, and hardly at all otherwise.

## Decision

- `footage.compare` writes one silent film: the take on the left, the character's film from `performance.look` on the right. The person's picture is scaled and turned upright, and
  nothing else is done to it. `match` pairs seconds of one with seconds of the other; between two pairs the take is stretched to fit.
- It goes to `art/preview/`. Films there are now cards in Results and play in the review viewer, as pictures were already.
- What a waited-for job lists as `produced` joins the files of the agent that waited, as an art tool's files do.

## Consequences

The film shows the person: it stays in their project, where the video is.
