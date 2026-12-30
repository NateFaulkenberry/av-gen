# ADR-3400: Gemini runs through the person's own Antigravity CLI, behind three walls

Status: accepted; built and tested against a stand-in for agy. The installer does not offer Gemini until one check against
the real agy has been made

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
The orchestrator starts an agent with AV Gen's `agent.start` (a role, a short name, what to do), sees them with `agent.list`
and ends one with `agent.stop`; Claude is never offered these. At most three agents work at once, or fewer if the person says
so. An agent's last words come back to the orchestrator as a message, as Claude Code's do. Engine works at Medium effort and
the others at High, until the person chooses.

**No agy is left behind.** Stop, an agent's end, another project, another assistant, closing Studio: each ends the process by
its own process id (SIGTERM, then SIGKILL after 1.5 s), and then what it started, which is known by a mark in its environment
that is made for that one launch. If Studio itself dies, a small watcher beside each agy sees it and does the same.

**The run folder** (`<temporary folder>/avgen-gemini/<project>/<role>`, 0700) holds the settings, the hook, the sandbox
profile and agy's temporary files. agy reads the ticket for AV Gen's tools from it whenever it starts the relay, so the file
stays for as long as the process does. The ticket is good for that one role and that one process.

**Three walls**, each tested with the other two removed:

1. *The rules and the launch check.* agy is given an allow list, and before each launch Studio asks it (`/permissions`,
   `/config`, `/hooks`) what is in force. The answers must equal what Studio wrote; the stream's `init` line must name the
   same agent, model, folder and mode. A check that cannot be read, or that has another shape than the known one, refuses the
   launch and says so. That includes a setting 1.6.5 did not have: a new version of agy can stop Gemini in Studio until
   somebody has read what is new. `GeminiLaunch` holds the command line and is only made by passing the check.
2. *The hook*, on every tool: `read_file` in the allowed folders, `search_web` and AV Gen's own tools. Anything else, a new
   tool included, is refused. agy ignores a hook that fails, so the hook's shell command answers "deny" when the guard did
   not end well, and the guard ends itself long before agy's time limit.
3. *A macOS sandbox* Studio writes around the process. It does not depend on agy. Of the person's home folder, other accounts,
   other disks and the shared temporary folders it opens only the project, the listed folders and what agy needs. The system's
   own folders and programs stay readable.

**What one wall alone does not stop** (`tests/integration/test_gemini_escape.cpp` holds each of these to it):

- The sandbox leaves agy its own folder, sign-in and chats, its run folder and the network, because agy needs them. The hook
  and the rules close those to the model.
- A hard link is the same file under another name, and the sandbox and the rules know a file by the name it was asked for by.
  The hook refuses a file with a second name. So a hard link put in a file's place after the hook has looked, and before
  agy reads, gets through. Only something that can already write in the project can do that; agy's own process cannot make one.
- A symbolic link put there in the same moment is stopped by the sandbox.

**`files.list` and `files.search`** give a Gemini role the looking around that Claude Code has in Glob and Grep. They follow the
session's path policy and are given to a Gemini session only. They and `agent.*` are unlisted in the registry: no tool list, count
or capability that Claude can ask for names them, so Claude's tools and answers stay as they were.

**The login keychain file is readable to agy, never writable.** agy keeps its Google sign-in in the login keychain. In the
sandbox, with that file closed, it reported that it was not signed in; with it readable, the sign-in worked. The file is
encrypted. No AV Gen process opens it, and its path and contents go into no log, report or crash file. If agy ever needs
to write it, the rule is not widened: the work stops and the owner decides.

**The person chooses, and agrees first.** One assistant is in use, chosen in Settings or in Create; Claude unless the person
says otherwise. It cannot change while a request runs or is paused. Each assistant keeps its own conversation in the project's
journal (`session` for Claude, as before; `geminiSession` for Gemini), and an iteration's record says `"assistant": "gemini"`
when Gemini was asked. With its next request an assistant is told what the other was asked and did since.

Before the first message to Gemini a person reads what goes to Google and agrees, once. A project Claude worked on last asks
again, because its chat, notes and pictures then go to another company. The control plane holds both: nothing that starts a
request can pass them. There is no such notice for Claude, by the owner's decision.

Studio asks `agy login --status` for its exit code and drops what it prints. It does that only when Gemini is in use or its
page of Settings is open. "Sign in" opens Terminal with `agy login`.

**agy does not update itself in the runs Studio starts** (`AGY_CLI_DISABLE_AUTO_UPDATE=1`). The person's own use of it is
not touched. Only Gemini models are offered, and paid credits are off (`"useG1Credits": false`).

## Not proved against the real agy

The owner limits real runs to one basic check at the end. The tests use a stand-in, which shows that Studio's side is
right, not that agy behaves as the stand-in does. These eight are accepted as known gaps:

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
- A hard link swapped in between the hook's look and agy's read, which gets through (above).

Added while building, for the one real check to show:

- The sandbox here is tighter than the one agy ran in: its temporary folder is the run's own, the user's temporary folder is
  closed, and opening an application or leaving a job behind is refused.
- agy gets a short list of environment variables, and the ticket for AV Gen's tools through `env` in `mcp_config.json`.
- The exact values of a few `/config` settings that were seen only as text (`statusLine`, `trustedWorkspaces`, `sandboxProxy`).

- Going on with a conversation from the run folder, after agy was started again.
- `agy usage --json` inside the sandbox, for the usage meter. Without an answer the meter says that nothing was reported.
- `agy login` started by the Sign in button.

The sandbox tests are not in this list: they run real programs under the real profile.
