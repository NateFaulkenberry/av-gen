# ADR-3087: The art agent's Read stays inside the project through a hook

Status: accepted

## Context

Claude Code's permission rules belong to the session, so the folders of ADR-3085 are readable by every subagent's Read,
the art agent's too. The owner's rule is that the art agent gains nothing. An agent definition cannot narrow a tool to a
path: on 2.1.330 `disallowedTools: ["Read(//x/**)"]` in an agent removes Read entirely, and a scoped entry in its
`tools` is ignored as a restriction (both measured).

## Decision

The art agent's definition carries a PreToolUse hook for `Read|Glob|Grep` whose command is
`'<Studio executable>' agent-read-guard '<project>' || exit 2`. `avgen agent-read-guard <root>` reads the hook's JSON
and exits 0 only for a path that resolves (symlinks and `..` included) inside the project; anything else, and anything it
cannot parse, exits 2 and Claude Code blocks the call with the reason. `|| exit 2` keeps it closed if the executable
cannot run. An allowed call still meets the session's deny rules. The art lane's Blender sandbox is unchanged.

The contract case shows the art agent reading the project and refused on the Desktop and on `~/.ssh`.
