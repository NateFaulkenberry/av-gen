# ADR-2662: the operator folder grant (U-2)

Status: accepted

## Context

ADR-2320 reserved a grant for the person's session ("a folder the person picked in a dialog", U-2) and `mayReceiveGrants(kind)`, but no grant existed: session permissions were fixed at creation and could only narrow. With no default projects folder (ADR-2660), New Project must write wherever the person chooses.

## Decision

`api::Session::grantWriteRoot(folder)` adds `folder` to the session's write roots. It is refused unless `mayReceiveGrants(client kind)` (only `ClientKind::Studio`, the person's operator session), unless the path is absolute, and unless it is an existing folder; a folder already inside a write root is accepted and changes nothing. It is a C++ call, not a tool: no client can ask for it over the wire, and the assistant's session cannot receive it.

Studio calls it through `ProjectHooks::allowFolder` when the person presses Create, Save (Save As) or Save the Copy, with the folder from the native chooser; a refusal is the failure sheet ("Couldn't create the project there").

## Consequences

Grants last for the session (the life of the app). A test covers each client kind, a relative path, a missing folder and a folder inside a granted one; the operator-session test creates a project only after the grant.
