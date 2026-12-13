# ADR-2600: the first real-account demo run's two failures

Status: accepted

## Context

The first real-Claude run of the acceptance demos aborted the journey (journey step 5) and left the C2 demo's iteration held for 29 minutes.

## Decision

1. The abort was a use-after-free in the demo driver: the annotate phase kept a card pointer from `findCard(create.results(), ...)`, and `results()` returns the groups by value, so the card pointed into a destroyed temporary. Its strings were garbage; the note record's strict `dump()` threw a json `type_error` 316 (invalid UTF-8) out of the frame. The driver holds the groups now, and `findCard` refuses an rvalue at compile time.
2. The journal append writes bytes that are not UTF-8 as U+FFFD rather than throwing (a file name or a model's words can hold them); a journal write must never take the app down.
3. The C2 demo's step 7 expected the show to cut a running Blender run off. A real art agent's run was over within 5 s, before the window opened, so nothing was cut off; the task was correctly Held (the card, Resume and Stop were all visible), but the driver then marked the step failed and skipped the Resume, leaving the task held until the phase timed out. Now a held show with the turn parked is enough, a cut-off run is reported when it happened, and the driver always closes and resumes. The product behaviour (a hold shown as a card, waiting for the person) is unchanged.

## Consequences

A hold waiting for a person has no timeout by design: the person is told, and can Resume or Stop.
