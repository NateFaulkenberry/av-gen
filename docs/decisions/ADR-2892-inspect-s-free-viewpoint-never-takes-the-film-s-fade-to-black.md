# ADR-2892: Inspect's free viewpoint never takes the film's fade to black

Status: accepted

## Context

Neon Dreams keys `post/grade/gain` from 0 to 1 over its first seconds. Inspect's free (editor) viewpoint renders through the film's output grade, so at 0:00 the person saw nothing until they moved the playhead.

## Decision

While the editor's own viewpoint is on screen (`Composition::viewingFromEditor`), a keyed or routed fade is lifted back to the parameter's authored base: the grade gain, scene brightness, exposure compensation and ISO are each raised to `max(value this frame, base)`. A static look (a base of 0.8) and brightening modulation are untouched; only a value that has gone below its authored level (a fade) is lifted. The film camera, Through views and every render do not enter this path (the branch is false), so their pictures are unchanged. `inspect.editor-viewpoint-ignores-film-fade` keys a fade-in on the fixture: the film view is black at 0:00 and the free viewpoint is lit.
