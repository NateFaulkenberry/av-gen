# ADR-3382: A lane stopped from outside ends its whole call as Cancelled

## Context

`cancelRunning()` on the Designer, Painter, Sampler and Houdini lanes killed the process then running. The call learned
why only from its own `cancelled` flag, which a stop from outside (a show starting) does not set. So the call ended as
an internal error of the application, and a stop that fell between two of a call's processes did nothing. A slow CI
runner showed it: the stop arrived while Designer was still reading the material, not yet rendering it.

## Decision

Each lane counts its stops (`ai/lane_stops.hpp`). A call's `cancelled` is true once its caller cancels it or a stop
arrives while it runs.

## Consequences

A stopped call ends Cancelled wherever it was, and starts no further process.
