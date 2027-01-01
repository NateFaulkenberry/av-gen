# ADR-3442: Listing the project's own files stays in the project's folder

Status: accepted (2026-12-31). Amends ADR-2667.

## Context

The first click on Inspect made macOS ask for the Desktop, and once that was answered, for Downloads, although the person
had used neither. Studio stood still until each was answered.

Inspect's Assets tab asks `asset.list` with `source: project`. The tool walked every folder the session may read (the
Desktop and Downloads among them) and only then dropped what was not the project's. Go to Anything's `#` did the same with
`asset.search`, though what it finds opens in that tab.

Measured on macOS 26.6 with a small app: opening or listing Desktop, Documents or anything in them makes macOS ask;
`stat`, `lstat`, `access`, `readlink`, `is_directory` and `weakly_canonical` do not. So holding these folders as read
roots, and deciding whether a path is in one, costs no question. Only a walk does.

## Decision

- `asset.list` with `source: project` walks the project's folder and nothing else.
- Go to Anything's `#` asks for that: the project's own assets.
- What a session may read does not change. A listing that was asked for the other folders, by an agent or by a person,
  still walks them, and macOS asks then.

## Consequences

- Studio lists the Desktop or Downloads only for a call that asks for files outside the project.
- With `source: project`, `cut` speaks of the project's files only; a full Downloads folder no longer sets it.
- `#` no longer finds files outside the project. The Assets tab could not show them.
