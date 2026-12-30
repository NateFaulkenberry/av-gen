# ADR-3400: Gemini runs through the person's own Antigravity CLI, behind three walls

Status: proposed (design approved; nothing built)

## Context

A person with only a Gemini plan should be able to use Studio's assistant. Claude's path must not change.
Google serves personal plans through Antigravity CLI (`agy`). Its terms allow running the unmodified program headless
behind another interface, with MCP servers.

Seen on agy 1.6.5 (the recordings in `tests/fixtures/agy/` are from those runs, with paths and ids replaced):

- By default it reads any file on the Mac. `"agentMode": ""` with an allow list closes that.
- Rules (`permissions`), MCP servers, hooks and the role text can all come from a private folder used as the working
  folder. Nothing is written into the person's project, and the project's own agy files are not read.
- The `init` line does not show the rules, and its tool list was the same whatever was allowed. The slash commands
  `/permissions`, `/config`, `/hooks` and `/agents` report the state in print mode, without a model.
- A read no rule allows ends the turn with an empty answer. A hook's refusal gives the model a reason, and it goes on.
- With `"toolPermission": "strict"` and a hook, allowed files were refused too.
- A hook that fails is ignored (Google's documentation): the call goes on to the rules.
- A message written during a turn is read after it. SIGINT ends the turn and then the process (exit 1), in about 2 s.
  `--conversation <id>` resumes it, with another model as well.
- `grep_search`, `find_by_name`, `list_dir` and `read_url_content` are accepted in a role's `tools` and do nothing.
- A role's `tools` cannot name `call_mcp_tool`; a role without `tools` has it.

## Decision

**One seam.** `AssistantSession` is what the control plane calls. `ClaudeSession` implements it unchanged;
`GeminiSession` turns agy's lines into the same `StreamEvent`s. What Claude Code is given is compared, byte for byte, with
a recording made before the change (`tests/integration/test_claude_launch_bytes.cpp`).

**Each role is its own process**, with its own settings, hook, ticket and attach endpoint. agy's own subagents stay off.

**Three walls**, each tested with the other two removed:

1. *The launch check.* The rules, mode, hook and agent agy reports must equal what Studio wrote. A check that cannot be
   read, or that has another shape than the known one, refuses the launch and says so.
2. *The hook*, on every tool: `read_file` in the allowed folders, `search_web` and AV Gen's own tools. Anything else, a new
   tool included, is refused.
3. *A macOS sandbox* Studio writes around the process. It does not depend on agy.

**The login keychain file is readable to agy, never writable.** agy keeps its Google sign-in in the login keychain. In the
sandbox, with that file closed, it reported that it was not signed in; with it readable, the sign-in worked. The file is
encrypted. No AV Gen process opens it, and its path and contents go into no log, report or crash file. If agy ever needs
to write it, the rule is not widened: the work stops and the owner decides.

**agy does not update itself in the runs Studio starts** (`AGY_CLI_DISABLE_AUTO_UPDATE=1`). The person's own use of it is
not touched. Only Gemini models are offered, and paid credits are off (`"useG1Credits": false`).

## Not proved against the real agy

The owner limits real runs to one basic check at the end. The tests use a stand-in, which shows that Studio's side is
right, not that agy behaves as the stand-in does. Open until a real run, or accepted as unproven:

- A broken hook (crash, time-out, garbage) really falls through to the rules, as documented.
- Rules in the person's own `~/.gemini` that allow everything: whether `--settings` replaces or joins them. The launch
  check refuses in either case if they show; the sandbox holds if they do not.
- The person's own MCP servers, hooks, plugins and rules stay out when there are some. (They were closed in a real run on a
  Mac that had none.)
- File writing beyond `write_file`, notebooks, browser tools, the marketplace, workflows and memory. The model did not list
  them among its tools; none was tried.
- A usage limit in the middle of a turn, and an expired sign-in: their exact words.
- A sign-in refreshed inside the sandbox, which may need the keychain written.
- Skills given through a role's file.

The sandbox tests are not in this list: they run real programs under the real profile.
