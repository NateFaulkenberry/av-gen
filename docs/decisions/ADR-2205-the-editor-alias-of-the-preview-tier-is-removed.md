# ADR-2205: the `editor` alias of the Preview tier is removed

- Status: Accepted (2026-11-26), eng/115-draft-renderer (115 Stage B item 5)
- Code: `src/rendering/render_quality.hpp` (`qualityTierFromName` accepts only preview, realtime, high, offline).
- Test: `tests/unit/test_draft_view.cpp` (`[adr2205]`).

## Context

`qualityTierFromName("editor")` returned Preview, for the name a plan once gave the interactive tier. The editor's
Draft view (ADR-2200) is not that tier, and two things called "editor" would be confused. The API's `tier` enum never
accepted it, no example project used it and no test called it.

## Decision

Remove the alias, with no shim (ADR-441). `--tier editor` is now refused like any unknown tier ("unknown quality tier
'editor' (preview|realtime|high|offline)"); a project whose render block names it falls back as any unknown tier does.
