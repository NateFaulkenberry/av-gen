# ADR-3069: a song's timbre is analysed on worker threads

Status: accepted (2026-12-19), eng/project-loading-s1

Builds on ADR-1020 (timbre features, a pure function of one analysis frame).

## Context

Loading a project with a `sonic` block analyses the whole song's timbre (`sonic::analyzeTimbre`) while the audio loads:
6,576 analysis frames in 1,299 ms of the main thread for Neon Dreams (its load log, Phase 1).

## Decision

`analyzeTimbre` cuts the song into contiguous runs of frames and analyses them on up to eight threads, one
`TimbreAnalyzer` each (its members are scratch). A run is at least 256 frames, so a short clip stays on one thread. The
result is the serial pass's to the bit (a test compares every field of every frame).

## Consequences

The load waits for one run instead of the whole song. Live timbre (`LiveTimbre`) is unchanged: it analyses one frame at a
time on the analysis thread.
