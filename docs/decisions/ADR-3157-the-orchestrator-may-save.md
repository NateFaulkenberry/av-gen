# ADR-3157: The orchestrator may call `project.save`; no other role, and nobody Save As

Status: accepted. Amends ADR-2413 (roles) and the endpoint's list of tools no attached role is offered (ADR-2321).

## Context

The project lifecycle tools (`project.create`, `project.open`, `project.close`, `project.save`, `project.save_as`) were
never offered to an attached role: they were the person's. So when a person told Claude to "save it", the orchestrator
had no way to do it ("Neither I nor the engine agent has a save tool", owner warm-up). The person had to find Save in the
menu, and a project the person never saved after a long request was exactly the one a close or a quit would lose.

## Decision

The owner approved the orchestrator saving. `project.save` is offered to the orchestrator (`avgen`) alone:

- `ai::roleMayCall` returns true for `project.save` only for `avgen`. The engine agent and the art agent, which work
  inside the orchestrator's request, are never offered it, and neither is anyone `project.save_as`: a path is the person's
  choice, and no code made a case for handing it out.
- The endpoint keeps refusing the lifecycle tools outright (`attachOffersTool`), except that `project.save` is decided by the
  role policy the endpoint was given (`AttachOptions::offered`). With no policy, nobody is offered it.
- A save inside a request: the call does not leave a bump owed for what came before it, and when the request commits,
  if the project is unsaved only because the commit's own undo entry came after the save, one comparison with the saved
  document clears it (`Session::commitTransaction`). A request that saved leaves a clean project clean, and one that
  changed more after saving, unsaved.
- The orchestrator's role text says when: "Call project.save only when the person asks you to save. Studio also saves the
  project by itself when each request ends, so do not save at the end of a request on your own. Saving under another name
  or in another place is the person's: you have no tool for it." (`ai/context.cpp`, Safety.)

## Tests

`tests/unit/test_c2_delegation.cpp` (`roleMayCall`: orchestrator yes, engine and art no); `tests/unit/test_api_attach.cpp`
(through the endpoint, with a role policy: the orchestrator lists `project.save`, the engine agent does not, nobody lists
Save As, open, create or close); `tests/integration/test_orchestrator_save.cpp` (the fake `claude` as orchestrator edits and
saves: the file has the edit and the project is clean after the request; as engine and art agents it cannot, and no Save As
works for anyone); `tests/unit/test_api_revisions.cpp` (a save inside a transaction).
