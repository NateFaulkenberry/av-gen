# ADR-3101: Studio's agents get whole answers, find the person's projects, and are told what to do with a model AV Gen cannot load

Status: accepted

## Context

A real Studio session (2026-12-19) hit eight problems:

1. `project.list` refused with "this session was given no folders it may write projects into". Studio gives its agents no
   write roots (ADR-2660), so in Studio it could never answer. The owner's spec named other projects of theirs (Neon
   Dreams in `~/Documents/AV Gen`), and the agent had no way to find them.
2. Big answers were lost. `capability.list` answered 104,961 characters, `job.list` 142,025, `asset.list` and
   `asset.search` with `limit: 200` over 60,000. Above its limit (25,000 tokens by default) Claude Code saves the answer
   to `<CLAUDE_CONFIG_DIR>/projects/<project>/<session>/tool-results/<file>.txt` and tells the model to Read it. That
   folder is inside Studio's preferences folder, a closed place (ADR-3085), and a deny wins over any allow, so every
   role's Read was refused. The agents then guessed asset paths (8+ NOT_FOUNDs).
3. `asset.inspect` on an `.obj` or `.fbx` answered "is not a kind of asset this engine lists" and nothing else.
4. Claude Code's auto memory was on: the system prompt told the orchestrator it keeps notes in
   `<CLAUDE_CONFIG_DIR>/projects/<project>/memory/`, also inside Studio's preferences, and its Read of `MEMORY.md` was
   refused (and no role may write).
5. A `document.patch` refusal for `procedural/material/bogus` offered "Related keys elsewhere: /clouds/bobs" and a
   clouds example: `bogus` is two edits from `bobs`, in an unrelated block.
6. Each refused dry run (`document.patch` with `dryRun: true`, an agent checking an edit) was a red error card in the
   Create chat.
7. A `document.patch` that added one group node (`/nodes/-`, `{kind: group, name: Z1_UFO}`) answered 148,070
   characters, and later ones 77,391 and 222,084: the answer grew with the project, not the patch. Measured on
   `examples/world/glowmere-valley-3.json` (the same patch, 283,322 characters): `overrides.kept` was 273,805 of them,
   every one of the session's 6,729 parameter overrides named because the rebuild re-applied it. The rest: `changed`
   3,179 (68 paths), the envelope's `changes` 5,015 (one per path), the new node's parameters 231. The 68 paths are
   values the patch did not touch, reported below.
8. `project.changes` answered 1,596,948 characters. The engine role is told to call it before finishing and list what it
   says, so the closing report was blind. It listed every change, each with its whole before and after value.

## Decision

### 1. project.list lists the readable folders' projects, read-only

The assistant's `api::Session` takes a source for the person's readable folders (`Session::setReadableFoldersSource`);
Studio's ControlPlane installs one that answers what the next Claude launch would get (`readAccessNow().folders`: the
same per-entry checks, at the moment of asking). `project.list` lists `<folder>/<name>/<name>.json` in each write root
(writable) and then in each readable folder (not writable), each project once. The answer gains `writable` (parallel to
`projects`) and `readOnlyRoots`; `root` is null when there is no write root. A session with no write roots and no such
source (every client but Studio's assistant) is refused exactly as before.

Why listing only, and not adding the readable folders to the engine session's read roots: the narrowest thing that makes
"find and read my Neon Dreams project" work. The agents already Read, Glob and Grep the readable folders with Claude
Code's own tools (ADR-3085/3086); what they lacked was knowing which folders there are projects. Opening another project
is the person's (U-4), and importing from it would widen what every engine tool may read, a separate decision.

### 2a. Every default answer fits one reply

- `capability.list` names each domain's operations (`{name, readOnly}`); `domain` gives one
  domain with every operation described. The descriptions are in `tools/list` already.
- `capability.list_tools` gives each tool's name, title and whether it only reads; with `domain`, the full descriptions.
- `asset.list` and `asset.search` take `offset` and answer `matches`, `offset` and `nextOffset`; a page stops at
  16,000 characters of records whatever `limit` asked for.
- `job.list` is newest first, 20 by default, each job a short line (id, tool, kind, state, phase, progress, times,
  `outputCount`, the error's message); `detail: true` gives job.status's records; `state` filters; the same character
  bound and `offset`/`nextOffset` paging.

And a guard for every other tool: `api::mcpCallToolResult` never hands over an envelope over
`kMcpAnswerBudgetChars` (24,000 characters). Over it, `result` is null (`changes` cut to 20), `success` is unchanged
(what the call did does not depend on how much of it is sent), a refusal keeps its code, message, recovery and the short fields of its details, and a warning `ANSWER_TOO_LARGE` gives the size, says
whether the call succeeded (a change that stands must not be repeated to see its result), carries the result's yes/no
and number fields (`applied`, `dryRun`, counts) and names the tool's arguments to ask for less. Per-tool paging gives useful answers; the guard makes sure no future tool, and no
big project, sends the agents back to a file. The budget: an asset listing spilled at about 60,000 characters, so
Claude Code's 25,000 tokens came to about 2.4 characters per token for this JSON; 24,000 characters is well inside.
A test calls every read tool with no arguments in a Studio-like session and checks the answer fits.

### 2b. Every role may Read its own session's tool-results folder, and nothing else of Studio's data

Each launch computes the session's folder, `<configDir>/projects/<projectKey>/<sessionId>/tool-results` (and, when the
conversation is resumed, the same name beside its transcript), as written and as resolved (the account's `projects` is
a link to the shared transcripts store). It is added as `Read(//<folder>/**)` for both forms, and the art agent's read
guard (ADR-3087) takes the folders as extra roots. For the allow to work, the closed-place entries that contain the
folder are dropped from `--disallowedTools` for that launch.

Why that is safe, and the conditions under which it is not done (`ai::sessionToolResultsAccess`):

- Under `--permission-mode dontAsk` a Read no allow rule covers is refused; measured on Claude Code 2.1.330 with no
  deny at all, every file of the preferences folder (the account's files, other transcripts, other sessions' results)
  is refused. The deny on the preferences folder only mattered where an allow could reach inside it.
- The allows are the project folder, the readable folders and this folder. A readable folder that touches a closed place
  is refused when checked (ADR-3085). Only entries that are Studio's own data (`studioDataPaths`: the preferences folder
  in use and `~/Library/Application Support/avgen`, as written and resolved) may be dropped; if a non-Studio closed
  place (`~/.claude`, ...) holds the folder, nothing is granted. If the project folder or any readable folder is inside
  or contains a dropped entry, nothing is granted and every deny stays. A path the rule language cannot carry, or a
  session id that is not one path component, grants nothing.
- What the folder holds is answers this session's own tool calls produced, which the model was meant to receive. No new
  information reaches it.

The `[.claude-cli]` contract case proves it on 2.1.330 with Studio's real account layout: a 130,000-character MCP answer
is saved and the model's Read of it works; the orchestrator, engine agent and art agent Read a file there as written and
as resolved; another session's results (also through `..`), another transcript, another project, the memory folder, the
account's files and a Grep of the preferences folder are all refused.

### 3. A model in another format: convert it to .glb

There is no OBJ, FBX or Blender importer (and none is added). The refusals of `asset.inspect`, `asset.get` and
`asset.import` for `.obj .fbx .blend .dae .3ds .stl .ply .usd* .abc .x3d .max .ma .mb .c4d` now say that AV Gen loads
models as glTF only and to convert to `.glb` first, which the art agent can do in Blender when it has Blender, then
import that. An image in another format is told PNG. Any other kind keeps the old recovery.

### 4. Claude Code's auto memory is off for Studio's sessions

Every Studio child runs with `CLAUDE_CODE_DISABLE_AUTO_MEMORY=1` (any parent value removed). Claude Code 2.1.330 reads a
true value as "off" whatever the settings say; measured: with it, no request's system prompt mentions an auto memory;
without it, the first one does. The memory folder stays closed.

### 5. A key elsewhere is offered only when it is plainly the same word

`patch_guidance` offers a key from another block only when it is the same name (case aside), one name inside the other
with at least six letters, or one edit apart in a key of five letters or more. A looser match is not offered and so
cannot bring its block's example. The object's own keys (and the `document.schema` pointer line) are what the refusal
offers then.

### 6. A refused dry run is no error card

`ai::Activity` carries `dryRun` (the call's arguments had `dryRun: true`), set by the tool runner for every role's calls.
`systemCards` makes no Error card for such a failure and does not count it toward "Recovered."; it stays a failed step in
the activity list. Every other failure keeps its card.

### 7. document.patch answers with counts, not every list in full

Each list in the answer (`changed`, `parametersAdded`, `parametersRemoved`, `findings`, `overrides.kept` / `yielded` /
`dropped`, `blocks` and each block's changes) carries its first 20, and `counts` gives every list's full length;
`detail: true` gives the lists in full. A refusal's `details.findings` is cut the same way, with `findingsCount`.
`applied`, `dryRun`, the hashes and the summary are always there, so the answer always says whether the patch applied.
The size guard (2a) still covers a `detail` answer that is too big.
The envelope's `changes` names the first 20 changed paths and then "and N more path(s)".

### 8. project.changes answers one page with counts

`counts` gives the number of changes of each kind, for all of them. `changes` is one page (40 by default, at most 500,
and at most about 16,000 characters): nodes and routes added or removed first, then the timeline, presets or sequence,
then parameter values, then nodes changed, then parameters added or removed. The kinds take turns, eight at a time, so
three hundred nodes added do not push the one value that was set off the page. A change carries `before` and `after`
when they are short (a number, a yes/no, a short string, up to four numbers); `detail` gives them however long. `kind`
and `target` (a prefix) filter, `offset`/`nextOffset` page, `matches` counts what passed the filter, and the summary says
how many more there are.

## Not done, reported

The Studio session's read roots include the shipped examples folder and the source tree's `assets/`, so `asset.list`
and `asset.search` surface builtin assets (for example `examples/biovalley/meshes/...`) by their absolute paths in the
repository. The agents cannot Read those paths with Claude Code (the repository is not a readable folder, rightly), which
is why the engine agent tried and failed to Glob/Read `examples/`, and why the art agent searched `biovalley/meshes/`.
Whether builtin assets should be offered to a self-contained project at all is a product decision, left open.

A scene rebuild (any `document.patch` of the scene) reports node values the patch did not touch as changed: on
glowmere-valley-3, adding one group node listed 68 rotation components, e.g. `[180, 31.03, 180]` became the equivalent
`[0, 149, 0]`, and others moved by float noise (-2.3270 to -2.32703); in a test scene, every node transform the
session had overridden showed as changed. Each such node then appears in `document.patch`'s `changed` and in
`project.changes`. Whether that is the rebuilt document taking up the session's live values (intended) or a rotation
read back from the transform (not) was not traced. It is reported, not changed; the answers above stay bounded whatever
it adds.

## Consequences

`job.list` changes order (newest first) and shape (short lines by default). `project.list`'s `root` may be null.
`asset.search`'s documented default is corrected to the 40 it always used. `document.patch` lists longer than 20 are cut unless
`detail` is set; a client that read `overrides.kept` in full asks for it. `project.changes` answers one page; its
`changes` items lose `before`/`after` when they are long unless `detail` is set.

## Amendment (2026-12-19): agents are offered none of the app's own assets

The open question above is decided. The owner: "agents shouldnt be offered any built in assets in the apps repo - these
will be going away soon". So:

- The assistant's session (the one every role's tool calls go through) no longer reads the app's examples folders
  (`exampleSearchDirs`: beside the executable, in the bundle's Resources, `AVGEN_EXAMPLES_DIR`, the source tree's
  `examples/`) or the source tree's `assets/`. Its read roots are the Desktop and Downloads, and the open project's folder
  by the session's rule. `asset.list`, `asset.search` and anything else that walks the read roots (the catalogue's
  suggestions included) see only the open project and those folders; `asset.get`, `asset.inspect`, `asset.import` and
  every other path tool refuse an app asset's path like any other path outside the roots.
- Claude Code's Read, Glob and Grep: the same folders become closed places (`appContentDenials`, a `--disallowedTools`
  rule each, as written and as resolved), so no role reads them even if a readable folder the person added holds them.
  The one exception: when the open project is inside one (the person opened an example from Examples), that folder is
  left open, so the open project stays readable.
- The person's own session keeps them (Examples, the asset browser), and the engine still loads whatever an open scene
  references: this is only about what agents are offered and can read.
- `asset.list`'s description no longer calls `builtin` "the shipped ones": it is what lies outside the project in the
  folders the session may read.

What this takes from the agents, found while checking what depended on `examples/`:

- `world.list_recipes` and `world.generate` walk the read roots for `*.recipe.json`. The shipped recipes are under
  `examples/`, so Studio's agents now find none (a recipe in the open project or on the Desktop still works). Each
  shipped recipe's asset library defaults to the source tree's `assets/manifest.json`, which is going away with the
  assets anyway. Not worked around.
- An agent can no longer open or read a shipped example to learn from it. No tool, skill or role text told it to; the
  engine agent tried once (the `examples/` Glob above) and was refused by Claude Code then too.
