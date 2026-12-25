# ADR-3293: The place that goes with a turn is the file's

Status: accepted

## Context

A performance keeps the body on the spot in its clip and gives the scene a path: a place and a heading for each frame. The place was measured about the middle of the character's feet. The scene turns
a model about the origin of its file. Most models have that origin between the feet, and the two are the same. One had it 16 cm behind them, and its planted feet slid 108 mm along the floor in a turn on the spot.

## Decision

The path gives the place of the file's origin that puts the body where the performance has it, worked out frame by frame from the same matrix that takes the body back to the spot.

## Consequences

Planted feet stay within a few millimetres through a turn, wherever the origin is. The test's character with its origin 30 cm beside the feet slid 111 mm on a turning walk, and slides less than 20 mm now.
A take published before this keeps the path it has. Build it again if its feet slide on a turn.
