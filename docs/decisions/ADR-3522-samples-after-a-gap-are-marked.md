# ADR-3522: samples after a gap are marked

Status: accepted

## Context

When the analysis thread was more than about 1.4 seconds behind, the audio callback dropped samples and said nothing. Every later
sample was then taken for an earlier one, by the length of the gap, until the next seek. The live sources already marked a gap
(ADR-1521); the song and the live input's main stream did not. A mark was also lost when 32 were waiting, which 33 seeks while
paused did.

## Decision

- `AnalysisStream::writeOrDrop`, for a callback: what does not fit is dropped and the place after it is marked. `write` keeps its
  meaning: it says how many fitted, and the rest are the caller's.
- A mark waits with the producer and is published with the first sample after it. Many marks with no samples between them take one
  place. While there is no room for a mark, nothing is written.

## Consequences

After a stall the analysis restarts at the right place, as it does after a seek.
