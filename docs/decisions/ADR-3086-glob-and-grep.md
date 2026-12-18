# ADR-3086: Listing and searching with Claude Code's Glob and Grep, scoped by the Read rules

Status: accepted

## Context

The owner: "if I drop a bunch of files in references/ it should be able to get a list." The roles had Read and no way
to list a folder.

## Decision

- The orchestrator gets `Glob` and `Grep` in `--tools`; the engine agent gets them in its agent definition. The art agent
  does not.
- There is no `Glob` or `Grep` allow rule. Claude Code applies Read rules to both: they reach the `--add-dir` folders and
  the `Read(//...)` allows, and the deny rules close them too. A bare `Glob` allow rule was measured to let Glob search
  the whole home; it would have defeated the scope.
- No AV Gen MCP tool (`files.list`) was added: the built-in tools' scoping held in every contract-case check, so a
  second implementation of the same boundary would only add surface.
