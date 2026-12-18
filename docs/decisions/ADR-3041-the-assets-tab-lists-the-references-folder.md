# ADR-3041: The Assets tab lists the project's references folder

Status: accepted

## Context

Files the owner attaches to a Create message are copied into the project's `references/` folder. Nothing showed them afterwards, so the only way to see what had been attached was the file manager.

## Decision

Inspect's Assets tab shows them in a References group under the asset rows: name (the path inside `references/`), kind `reference`, size and presence, with the full path as the tooltip. The folder is read by `listReferences` (hidden files skipped, subfolders walked, sorted, capped at the asset limit) about every two seconds while the tab is shown and on Refresh. The search box filters them by name, and the kind list gains `reference`. A click picks a row; a double-click shows the file in the folder (`host.reveal`). There is no asset detail for them, so a click does not change the Inspector's subject. `test_inspect_logic` covers the listing and the filter; `assets.references-listed` puts a file in the folder and checks the row appears and goes.
