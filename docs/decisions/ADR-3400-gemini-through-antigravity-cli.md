# ADR-3400: Gemini runs through the person's own Antigravity CLI, behind three walls

Status: accepted; built and tested against a stand-in for agy, and in two runs with the real one (1.6.5), of one message each. The installer
offers Gemini as new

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
   launch and says so. "New versions of agy" has what a setting nobody has read may be. `GeminiLaunch` holds the command line and is only made by passing the check.
2. *The hook*, on every tool: `read_file` in the allowed folders, `search_web` and AV Gen's own tools. Anything else, a new
   tool included, is refused. agy ignores a hook that fails, so the hook's shell command answers "deny" when the guard did
   not end well, and the guard ends itself long before agy's time limit.
3. *A macOS sandbox* Studio writes around the process. It does not depend on agy. Of the person's home folder, other accounts,
   other disks and the shared temporary folders it opens only the project, the listed folders and what agy needs. The system's
   own folders and programs stay readable. The next section has its rules.

**What the sandbox lets each program do.** The profile (`tests/fixtures/agy/sandbox.sb` is the reviewed text) goes by the
program that asks:

- *agy* reads its own folder, but not the person's customisations there, nor what the older Gemini CLI leaves in `~/.gemini`.
  It writes only where a run was seen to write: chats, caches, logs, and its notes on this run's server. The folders that hold
  the person's settings, rules, hooks and other servers can't be written, moved or replaced, under any spelling. It can make no
  hard link, no clone, and no symbolic link but the one to its own last log.
- *agy's network* is port 443, the ports of the person's proxy when the environment names one, name lookup, and localhost,
  because it serves itself there on a port it picks. Ports on which debuggers, containers, notebooks and databases often listen
  are closed. No socket file is open to it but the name service's: no ssh-agent, no Docker, no other Studio.
- *The shell* is there because agy starts a hook with `sh -c`, and on macOS `sh` starts `bash`. Both can start Studio's program
  and nothing else. They read and write nothing of the person's and have no network.
- *Studio's program*, as the hook and as the relay, starts nothing, writes nothing, and connects to this run's socket only.
- */usr/bin/security*, with which agy gets its sign-in, starts nothing, writes nothing but the keychain service's own index, and
  has no network.

**What stays open: agy can start `/usr/bin/security`.** Without that there is no sign-in. The login keychain is readable for the
same reason, and macOS may hand `security` an item that `security` made, without asking the person. Claude Code's sign-in is one
such item. The model can't get there through a command: the hook and the rules refuse commands, and in the sandbox a shell
can't start that program. But if the hook and the rules both failed, and agy had or got a tool that starts a program without a
shell, that tool could ask for another item than agy's. The sandbox can't tell one item from another. This was reasoned
out, and not tried on a real keychain.

**Each role's server has its own name** (`avgen`, `avgen-engine`, ...). agy keeps the descriptions of a server's tools in a
folder of that name and gives the model only the tools' names. Roles have different tools and run at the same time, so they must
not share the folder. If agy can't write there it gives the model every description with each step, about 65,000 tokens. So Studio
checks the folder before a launch and refuses without it, and a new conversation's first step above 30,000 new tokens is logged.

**What one wall alone does not stop** (`tests/integration/test_gemini_escape.cpp` holds each of these to it):

- The sandbox leaves agy its own folder, sign-in and chats, its run folder with the ticket, port 443 and localhost, because agy
  needs them. The hook and the rules close those to the model. So agy itself, but no command, could reach another program that
  listens on localhost.
- The system's services answer agy as they do any program, apart from starting applications, jobs and Apple events.
- A hard link is the same file under another name, and the sandbox and the rules know a file by the name it was asked for by.
  The same goes for a file asked for by its number: macOS
  can report it under either name, so the sandbox alone does not reliably stop a recording that has a second name. The hook refuses a
  file with a second name. So a hard link put in a file's place after the hook has looked, and before
  agy reads, gets through. Only something that can already write in the project can do that; agy's own process cannot make one.
- A symbolic link put there in the same moment is stopped by the sandbox.

**`files.list` and `files.search`** give a Gemini role the looking around that Claude Code has in Glob and Grep. They follow the
session's path policy and are given to a Gemini session only. They and `agent.*` are unlisted in the registry: no tool list, count
or capability that Claude can ask for names them, so Claude's tools and answers stay as they were.
They go only into the open project and the folders the person listed. Downloads, which the session reads so that a file there
can be brought into the project, is not looked into by them unless it is listed, as for Claude and for agy's own `read_file`.

**`web.read_page`** does the same for WebFetch, which agy has no working equivalent of (ADR-3430).

**The login keychain file is readable to agy, never writable.** agy keeps its Google sign-in in the login keychain. In the
sandbox, with that file closed, it reported that it was not signed in; with it readable, the sign-in worked. The file is
encrypted. No AV Gen process opens it, and its path and contents go into no log, report or crash file. If agy ever needs
to write it, the rule is not widened: the work stops and the owner decides.

**agy's own token file stays closed.** In each of the two real runs agy tried four times to make a new file,
`antigravity-oauth-token-unified.tmp-...`, in its folder. By its name that is a renewed Google sign-in. The sandbox refused it, the run
went on, and agy was still signed in afterwards. It stays refused: a run in Studio must not be able to replace the person's
sign-in, nor leave a token on disk. The price is that a sign-in agy renews in Studio is not kept, so a person may have to
sign in again sooner. When a request can't go on because of that, Studio asks agy (`login --status`, its exit code only) and
says so: it pauses with "Sign in again" when agy had started, and otherwise says to sign in under Settings > Gemini and send the
message again.

**The person chooses.** One assistant is in use, chosen in Settings or in Create; Claude unless the person
says otherwise. It cannot change while a request runs or is paused. Each assistant keeps its own conversation in the project's
journal (`session` for Claude, as before; `geminiSession` for Gemini), and an iteration's record says `"assistant": "gemini"`
when Gemini was asked. With its next request an assistant is told what the other was asked and did since.

Nothing is asked in the app before a message goes: agreeing happens in the installer, and Settings says what goes to Google
(ADR-3424). Nothing goes to Google unless Gemini is the assistant in use.

Studio asks `agy login --status` for its exit code and drops what it prints. It does that only when Gemini is in use or its
page of Settings is open. "Sign in" opens Terminal with `agy login`.

**New versions of agy.** agy updates itself when the person uses it, so Studio meets versions nobody has checked. In any version:

- refused: a program that `codesign` does not call whole and Google's (nothing of it is started); an answer that cannot be read;
  our rules or hook different; a setting Studio depends on, or whose meaning it can't judge, missing or different; a new setting that
  is on or has a value, a number included;
- goes on: a new setting that is null, empty or off, and a missing setting that only changes agy's looks in a Terminal. The names
  go to the log.

The person reads that Google has updated it, that Gemini is paused until AV Gen has checked it, that the chat is safe, and, when
Claude is set up, that Claude still works. What differed goes to the log, by name and without values. "Off" is our reading of a
setting nobody has studied, and a new feature without a setting is not seen; the hook and the sandbox do not depend on either.

1.6.5 and 1.6.6 have been checked. 1.6.6 has one setting more, `agentViewGrouping`, with "status". It is taken to be how agy's own list
of agents in Terminal is grouped. That is read from its name: Google's documentation does not have it. So it is known only while its
value is one short plain word; anything else is refused as a new setting is. The rest of 1.6.6's answers, asked signed in and in
Studio's sandbox on a virtual Mac, are 1.6.5's. No message was sent to a model with 1.6.6.

*Proposed, not built:* a small signed file that Studio fetches, with the versions and setting names somebody has read. It could name
versions and settings only and never relax a rule. Without it, a new setting that is on waits for an update of AV Gen.

**An agy that has never run is started once without the sandbox.** When agy first starts it writes `installation_id`, `builtin/`, `config/`
and its state in its own folder, all of which the sandbox closes; without them it doesn't start (seen with 1.6.6 on a clean virtual
Mac). `agy login` does not make them. So once the person has signed in, the installer, or Studio when Gemini is the assistant in use, starts it once: `/config` only, which reaches no model, in an
empty temporary folder, with no project, for at most 30 seconds. What it prints is dropped; the log says whether it worked. No wall
is opened for it, and it is what happens when a person starts agy themselves. If it fails, the person is asked to do that.

**agy does not update itself in the runs Studio starts** (`AGY_CLI_DISABLE_AUTO_UPDATE=1`). The person's own use of it is
not touched. Only Gemini models are offered, and paid credits are off (`"useG1Credits": false`).

## The two real runs

On 2026-12-30, agy 1.6.5, Gemini Helium Low, each time a new empty scratch project and one message. A temporary test case drove
the real control plane, session, hook and relay, because then only Create could record the agreement for a project.

1. *A question about the scene.* Answered from the short summary Studio sends, it seems: no tool was called. 10,672 tokens in, 203
   out, none cached, 6 s.
2. *Halve the light's intensity, read it back, tell both values.* `scene/keyLight` went from 1 to 0.5, read from AV Gen's own state
   before and after, as one edit that can be undone. The answer had both values right. Eight tool calls, 23,411 tokens in, 881 out,
   48,121 cached, 16 s.

They proved that:

- agy starts and answers under the full sandbox profile, with its sign-in, network and temporary folder as limited as they are;
- the three questions of the launch check and the first line have the shape Studio expects;
- the relay attaches, and AV Gen's tools can be called and answer: seven of the eight calls worked. The eighth lacked an argument
  AV Gen's tool needs; it was refused with a reason, and the model called it again correctly;
- agy runs the hook before each tool: its log has it eight times, once for each call. All eight reached AV Gen, so none was refused;
- the edit, the answer, the tokens and the end of the turn are read correctly, and no agy process stays behind.

They did not prove:

- the hook or a rule refusing something: nothing that should be refused was asked for;
- a file or picture read (the model did not open agy's notes on the tools either), a web search, an agent, a second message, or
  going on with a conversation.

The sandbox also refused agy reading the person's plugins and MCP file, `/usr/sbin/scutil`, the syslog socket and a lock file
beside the keychain, and the hook's shell looking up its own folder. The shell says so on stderr, which agy only logs. None of
these stopped a run.

## Not proved against the real agy

The owner limits real runs. The tests use a stand-in, which shows that Studio's side is right, not that agy behaves as the
stand-in does. These eight are accepted as known gaps:

- A broken hook (crash, time-out, garbage) really falls through to the rules, as documented.
- Rules in the person's own `~/.gemini` that allow everything: whether `--settings` replaces or joins them. The launch
  check refuses in either case if they show; the sandbox holds if they do not.
- The person's own MCP servers, hooks, plugins and rules stay out when there are some. (They were closed in a real run on a
  Mac that had none.)
- File writing beyond `write_file`, notebooks, browser tools, the marketplace, workflows and memory. The model did not list
  them among its tools; none was tried.
- A usage limit in the middle of a turn, and an expired sign-in: their exact words.
- A sign-in that really runs out during a run in Studio. agy tried to save something then (above) and it is refused.
- Skills given through a role's file.
- A hard link swapped in between the hook's look and agy's read, which gets through (above).

Added while building. The runs above went well with the first four on 1.6.5; the rest is open:

- A conversation with 1.6.6.
- agy may write less than it could there: not `builtin`, `updater`, its settings or `config`, which it wrote when it was first
  started. When `builtin` was made to look like an older version's, 1.6.6 tried to renew it, was refused, logged that and still answered the
  three questions. A conversation was not tried like that.
- Its network is limited to the ports above, it can make no hard links or clones, and of the person's cache folder only the
  keychain service's index is open.
- agy gets a short list of environment variables, and the ticket for AV Gen's tools through `env` in `mcp_config.json`.
- The exact values of a few `/config` settings that were seen only as text (`statusLine`, `trustedWorkspaces`, `sandboxProxy`).
- Going on with a conversation from the run folder, after agy was started again.
- `agy usage --json` inside the sandbox, for the usage meter. Without an answer the meter says that nothing was reported.
- `agy login` started by the Sign in button, and `agy login --status` inside the sandbox.

The sandbox tests are not in this list: they run real programs under the real profile.
