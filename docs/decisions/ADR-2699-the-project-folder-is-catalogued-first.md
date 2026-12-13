# ADR-2699: the project's assets folder is catalogued first

Status: accepted

## Context

ADR-2667 made `asset.list` filter by `source` before applying its result limit. The catalogue underneath has a
limit of its own, though. `catalogAssets` stops walking at 2,000 files, and Studio passes the project folder after
the shipped and external roots. With the shipped assets linked in, those roots hold more than 2,000 files. So the
walk ended before it reached the project, and Inspect's "This project" still showed "No assets in this project
yet". The Studio E2E test `regress.inspect-assets-this-project` still failed after ADR-2667 merged: the panel read
"0 in this project" and "of 2,000 visible".

## Decision

`catalogAssets` walks `<project>/assets` first, but only when one of the authorized roots it was given already
covers that folder. The order of the walk changes; what may be read does not. Duplicates are removed as before.

Unit test: "asset catalog keeps the project's own assets when the limit cuts the walk". E2E test:
`regress.inspect-assets-this-project`.
