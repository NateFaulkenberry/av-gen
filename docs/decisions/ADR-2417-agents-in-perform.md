# ADR-2417: Agents in Perform: one line, no controls

- Status: Accepted (2026-12-07), ui/114-f3-perform-chrome (Studio UI overhaul plan Phase F, piece F-10).
- Builds on ADR-2391 (a task Held while a show runs, `TaskState::Held {show}`) and ADR-2416 (the Perform screen).
- Code: `ui/studio/perform_rides.*` (`performAgentLine`), `ui/studio/store.hpp` (`AgentTask::heldForShow`),
  `ui/workspace/create_logic.cpp` (the projection sets it), `ui/workspace/perform_workspace.cpp`.
- Tests: `tests/unit/test_ui_perform_chrome.cpp`.

## Decision

1. While a show runs, the control plane holds the assistant's task (ADR-2391). Perform says so in **one line** under the
   performer controls: `<the request>: held during the show`. Its tooltip says "It resumes from Create after you leave
   Perform." There is no button: nothing in Perform resumes, stops or answers a task.
2. The line is shown only for a task that is Held because a show runs (`AgentTask::heldForShow`, set from the Create
   projection's `HeldShow` status), never for one held on a decision or working, and not once it has finished.
3. After the person leaves Perform, the task resumes through Create's existing controls (the "Show ended: Resume?" card,
   ADR-2391); this piece adds none.
