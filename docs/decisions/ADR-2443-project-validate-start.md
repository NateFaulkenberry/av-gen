# ADR-2443: `project.validate_start`: project.validate as a CPU job

- Status: Accepted (2026-12-09), eng/113-asset-tools
- Code: `src/api/document_tools.cpp` (`validateProjectFile` takes a stage callback; `project.validate_start`).
- Tests: `tests/unit/test_api_asset_tools.cpp` ("project.validate_start ...").

## Decision

`project.validate` keeps its contract: synchronous, the same output, for one-shot clients (`avgen call`, scripts). A new
`project.validate_start` takes the same `path` and returns `{job}`; the finished job's `result` is exactly
`project.validate`'s answer. The body resolves the path, or writes the scratch copy of the open project (the one thing
that needs the Engine); the load on a private Offline engine, the schema checks and the route audit run on the worker,
with progress (reading, loading, checking the scene, auditing the routes) and a cancel check between stages. A cancelled
validation ends `cancelled`.

It is a new tool rather than a `background` flag because the output shape differs, and an output that is sometimes one
of two shapes cannot be pinned by the catalogue. Studio moves to it; nothing is removed, so the API level is unchanged.
`liveShow: never`, as `project.validate`.
