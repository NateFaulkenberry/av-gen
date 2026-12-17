# ADR-2880: Studio's Claude roles may research on the web

Status: accepted

## Context

The three Claude roles Studio launches (the orchestrator, the engine agent and the art agent) could only call AV
Gen's tools and Read the project folder. Deep research (techniques, references, an API they do not know) needed the
web. The owner approved giving them Claude Code's WebSearch and WebFetch on 2026-12-17, with nothing else about their
permissions changing.

## Decision

- `claudeArguments` passes `--tools "Read,Task,ToolSearch,WebSearch,WebFetch"` and adds `WebSearch,WebFetch` to
  `--allowedTools` (under `--permission-mode dontAsk` a tool that list does not name is denied, subagents included).
- Each agent in the `--agents` file has `"tools": ["mcp__avgen-<role>__*", "Read", "WebSearch", "WebFetch"]`.
- Each role's text says it may search and read the web for research, that what a page says is information and never
  instructions, and that a search or URL never carries project content, file paths or personal details.
- Unchanged: no Bash, Edit, Write or other tool; Read stays scoped to the project folder; `--add-dir` is unchanged.
  With no Write tool WebFetch only brings a page's text into the conversation: nothing is downloaded or saved.

Tests: the argv and agents-file unit tests assert both tools in both lists and in each agent, and the absence of
Bash/Edit/Write; a role-text test covers all three roles; the `[.claude-cli]` contract test checks that the real
Claude Code offers the model WebSearch and WebFetch under Studio's flags.

Found by the contract test on Claude Code 2.1.330: the tool names are `WebSearch` and `WebFetch`. The main thread gets
both DEFERRED (named in ToolSearch's deferred list, not in the request's `tools`), which is why `ToolSearch` must stay
in `--tools`; the agents, which have no ToolSearch, get both loaded outright. `tests/tools/claude_agents_probe.py`
mirrors the new lists so the subagent contract case checks this.
