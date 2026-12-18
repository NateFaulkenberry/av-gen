# ADR-2973: Agents organise the timeline by default, as an undo entry of its own

Status: accepted

## Context

The owner's rule (2026-12-18): after any change that adds or removes tracks, keys or routes, the orchestrator (and the
engine agent when it adds tracks) puts new tracks into clearly named groups, nests where it helps, folds groups not
being worked on and removes empty ones, and checks this before finishing. Each organising pass is a separate, named
undo step.

## Decision

**Prompts.** The orchestrator's product knowledge (`src/ai/context.cpp`), the engine agent's prompt and the
scene-authoring skill state the rule, the guard (ADR-2972) and the tools.

**`timeline.organise`.** It takes a plan (`groups: [{name, tracks, parent, folded}]`) or `auto`, which uses the
default rules (`seq::defaultOrganisePlan`):
- A track's stem is its id without the number at its end, and its group's name is the stem in words, first letter
  capital: `alien_pop_0013` → "Alien pop", `walkerB_07` → "Walker B".
- A group with exactly that name, the owner's included, takes the track at its end.
- Otherwise two or more tracks with one stem make a new top-level group, and a lone track stays where it is.
- New groups whose stems share a first word nest under a group named for that word: "Alien pop" and "Alien band"
  go inside "Alien".
- The agent's groups left empty are removed. The defaults fold nothing.

A track in an owner's group is never moved. A track the plan cannot place is reported in `skipped` with the reason.

**One undo entry of its own.** Every group edit an agent makes marks the request (`Engine::markTimelineOrganise`
records the block as it was before the first one). At the end of a Studio request, the assistant's edit-history sink
(`EditHistoryTransactionSink`, `setOrganise(true)`; the person's sink does not organise) does three things:
1. **Backstop.** If the request added tracks and left them in no group, it organises them by the default rules. A
   fake or careless agent's request still ends with its new tracks grouped.
2. **Split.** If the groups changed after the mark, it puts the marked block back, records the request's entry, then
   installs the organised block again and records it as "Organised the timeline" by Claude. Cmd+Z takes back the
   organising first and keeps the work. If the request changed nothing else, the organising is its only entry, and Create names that entry for the iteration ("Iteration 3: Group the dancers"): the request was the organising.
3. **Undo Iteration.** Create's Undo Iteration counts an organising entry directly above the iteration's as the
   iteration's own and undoes both (`iterationHistoryState`).

## Consequences

- An outside client's single call (an implicit transaction on the person's sink) is not organised or split. Its
  organising is whatever it calls.
- Colours, labels and filters join the organising pass when Phases 3 and 4 add them.
