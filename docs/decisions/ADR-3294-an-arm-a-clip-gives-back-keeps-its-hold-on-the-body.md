# ADR-3294: An arm a clip gives back keeps its hold on the body

Status: accepted

## Context

The side an elbow points to is a marker that rides on the chest. How much it rides is a weight, and it is always 1, so the poses did not write it. A clip that has the arms did. Blender mixes a value that
only the upper layer writes with nothing: as the clip faded out the weight went to 0, and on the frame the clip ended the marker stopped riding on the chest. In a body turned away from where it started
the marker jumped half a metre, the elbow went to the other side of the arm in one frame, and the hand moved 173 mm. The arm stayed wrong until the end of the performance.

## Decision

Every hand key of a pose writes the weight too.

## Consequences

The arm comes back to exactly where the poses have it. Only performances in which a clip has the arms for a part of the time, or shares them with the poses, change. Poses alone, clips that have the arms
from beginning to end and clips that follow on each other do not.
