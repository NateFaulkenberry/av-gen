# ADR-3422: The message box says when the agents can't work in the project's folder

Status: accepted.

## Context

The agents get the open project's folder wherever it is. A request could still be sent when they could not work in it: the folder
cannot be written, the project was moved or deleted while open (ADR-3414), or it is in a place closed to agents (ADR-3085). The
person found out from the agent's failure. Files the project uses from outside its folder fail the same way, one at a time.

## Decision

- In those three cases one line above the message box says why, in plain words. Words can be typed; Send is there and disabled,
  and Enter does not send. The line has "Save a Copy..." (the ordinary Save As). No button while AV Gen is about to follow a move
  by itself; the line then says what it waits for. A request already running is left alone. Unsaved work is as before.
- Saving a copy of the same work keeps the words and the attachments, so Enter sends them at once. Opening another project
  clears them, as before. The two are told apart by the engine's project generation, which Save As does not change.
- Files outside the folder give a warning only, with the count. Files in a readable folder and files that come with AV Gen are not
  counted. "Import into Project" is offered when it would bring at least one in. The line can be put away until the count changes;
  that is remembered for this run of AV Gen.
- The project banner stays: it is about saving, the line is about the agents.

Nothing about what an agent may read or write changes.
