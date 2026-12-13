# ADR-2667: "This project" lists the project's own files, filtered before the limit

Status: accepted (2026-12-13)

## Context

Inspect's Assets panel showed "No assets in this project yet" for a project whose `assets/models/` held two models
the art agent had made. The panel asked `asset.list` for the first 200 of every visible asset (examples, shipped
assets, Desktop, Downloads and the project: about 2,000) and filtered those for project files on the client, so the
project's own files were cut off before the filter saw them.

## Decision

`asset.list` takes an optional `source` (`project`, `builtin` or `external`) that filters the catalogue before the
search and the limit; `totalVisible` then counts the filtered catalogue. Inspect's "This project" sends
`source: "project"` and asks again when the scope changes.

## Consequences

- A project's own assets always list under "This project", whatever else is visible.
- Agents can list a project's files directly with the same parameter.
- Test: the PoC asset test lists with `source: project` and `limit: 1` and gets the project's model.
