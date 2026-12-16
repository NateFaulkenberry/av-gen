# ADR-2793: The Assets tab shows the project's own assets, with no cap in practice

Status: accepted (2026-12-14), ui/114-self-contained-projects

The "This project / All visible" control is gone from Inspect > Assets. The tab asks `asset.list` with `source: project`
and shows what comes back; a project does not reference what lies outside it (ADR-2790), so there is nothing else to look
for there. `asset.list` with `source: project` takes a `limit` up to 5,000 (the catalogue's 200 stays for other sources), and the
"Paging past the first 200: not in this build" line is gone with `AssetScope`, `assetsInScope`, `setAssetProjectOnly` and
`AssetList::pagingKnown`/`totalVisible`.
