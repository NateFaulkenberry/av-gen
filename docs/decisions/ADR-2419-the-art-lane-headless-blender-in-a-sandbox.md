# ADR-2419: the art lane: headless Blender in a sandbox, through the runner (C2 Piece 3)

- Status: Accepted (2026-12-08), eng/c2-piece3
- Code: `src/ai/art_sandbox.{hpp,cpp}` (the profile generator), `src/ai/mcp_stdio_client.{hpp,cpp}` (the MCP client),
  `src/ai/art_lane.{hpp,cpp}` (the tool table, finding Blender and blender-mcp, the prelude, the produced-file diff, the
  lane), `src/ai/tool_runner.*` (the second lane), `src/ai/agent_roles.*` (the art role text; Blender tools are the art
  role's alone), `src/ai/control_plane.*` (the lane, its tools in the assistant's registry, `offered`),
  `src/ai/delegation.*` (`produced`), `src/app/claude_accounts.*` (`ClaudeSettings::agents`), `src/app/application.cpp`.
- Tests: `tests/integration/test_art_lane.cpp`; the stand-in `tests/tools/fake_blender_mcp.cpp`. Hidden `[.blender]`: the
  real Blender and blender-mcp, named by `AVGEN_TEST_BLENDER` and `AVGEN_TEST_BLENDER_MCP`.
- Builds on: ADR-2413 (roles and delegation), ADR-2391 (holds), ADR-2412 (the live policy). The C2 plan, sections 4 and 6.

## Context

The art agent makes assets in Blender. The existing Blender MCP (`blender-mcp`, the blender.org lab project) runs any
Python as the person, and its calls would never pass Studio's runner: no Stop, no show hold, no budget, no attribution. The
plan (section 4.1) chose to run it under Studio's control, sandboxed, and to re-offer its background tools through the
runner. Owner decisions: headless Blender only, Blender never opens a window; AV Gen never reads or holds a Claude token;
nothing is installed without the owner.

## Decision

1. **Tools.** Nine of blender-mcp's background tools are re-offered to the art role under AV Gen names, in one table
   (`artToolSpecs`, risk R8): `blender.run` (`execute_blender_code_for_cli`), five `.blend` readers (`blender.summary`,
   `missing_files`, `linked_libraries`, `path_info`, `usage_guess`; the `*_for_cli` tools) and three doc tools. The tools
   that drive the person's open Blender are never offered. They live in the assistant's registry (`SessionOptions::extraTools`,
   so `tools/list` carries their schemas), not in the engine's catalogue; their bodies refuse, and the runner runs them on the
   art lane. `roleMayCall` gives them to the art role only; the plane's `offered` also needs the lane to be on. A tool the
   running blender-mcp no longer lists is off; without `execute_blender_code_for_cli` the whole lane is.
2. **Annotations.** `blender.run` writes files under `art/`, outside the snapshot domain: `mutatesSession`, not undoable,
   not destructive (no confirmation card), `write` and `subprocess`, live `Never`. The `.blend` readers start Blender: read-
   only, live `Never`. The doc searches: read-only, `Safe`.
3. **The server.** Studio spawns blender-mcp itself (`McpStdioClient`: stdio JSON-RPC, `initialize`, `tools/list`,
   `tools/call`, `notifications/cancelled`) in a process group of its own, as `sandbox-exec -f <profile> <launcher>`. Its
   environment is built from nothing: HOME and TMPDIR in the lane's 0700 scratch folder, Blender's user folders there too,
   `BLENDER_PATH`, and `BLENDER_MCP_PORT=1` so its "is the person's Blender open?" probe can never reach the add-on's port.
   The working folder is `<project>/art`. A `.blend` must exist for blender-mcp to start Blender, so the lane makes an empty
   one once per scratch folder, with one sandboxed `blender --background --factory-startup` of its own.
4. **The sandbox** (`artSandboxProfile`). `allow default`, then: no network (localhost included); no writes but `art/`,
   the scratch folder and the terminal devices; no file data under the home folder but the project, the blender-mcp venv
   (and its source checkout for an editable install), its interpreter under its real name and the Blender bundle; no exec
   but those; and LAST, so no rule above can reopen them, no read, metadata or write under `~/.claude`,
   `~/Library/Keychains` and `/Library/Keychains`, and no lookup of the Security server's Mach services. Two lessons of
   writing it: an `allow file-read*` does not undo a `deny file-read-data` (the operation names must match), and the kernel
   matches resolved paths (a symlinked interpreter is allowed under its real name). The generator refuses a relative path, a
   path it cannot quote, an art folder outside the project, a writable folder inside a never-open one, and a read or exec
   root that holds the home folder (a launcher whose interpreter is `/bin/sh` would name `/`).
5. **CPU only is a rule, not a wall** (R5). Blender probes Metal at start-up and crashes when IOKit is denied, so the
   sandbox cannot keep it off the GPU. A `render_pre` handler cannot either: the render's settings are copied before it
   runs. The prelude Studio prepends to every `blender.run` sets Cycles on the CPU, no GPU compute device, at most 32
   samples and 1280 pixels on the long side (512 until the review images were raised to a size the person can judge), re-applied after any file load; the role text says never the GPU, EEVEE or
   Workbench.
6. **The second lane.** `blender.*` calls run on the runner's second worker, so a long Blender run does not block the
   engine agent. Holds, decisions, budgets (one count across both lanes), cancel and attribution apply to both. A Blender
   tool is refused while a show holds the task, read or not; a show that starts mid-run cuts it off (the lane kills the
   server's process group, which holds the Blender it started; `cancelRunning` takes no lock the runner holds), the call
   is answered as held (`details.cutOff`), listed with the refused writes, and noted. Stop cancels it the same way.
7. **Produced files.** After every call the lane diffs `<project>/art/` (regular files, links not followed): the result has
   `produced[]` `{path, bytes, sha256}` and `removed[]`, and the delegation's record collects `produced` (additive to the
   Piece 2 record, for Piece 4's previews). A GLB reaches the scene only through `asset.import`, the attributed engine change.
8. **Settings.** `ClaudeSettings::agents {blender, blenderMcp}` (absolute or empty). Found otherwise: Blender in
   `/Applications/Blender.app`, then `blender` on PATH; blender-mcp on PATH, then `~/.local/bin`. Never installed; a `uv` or
   `uvx` launcher is refused (it may download). Without either, or without `sandbox-exec`, the lane is off and
   `ControlPlane::artLaneStatus().reason` says why. The Settings page itself is Piece 6.
9. **The art role** has two texts: without Blender (Piece 2's), and with it (the conventions: GLB into `art/out`, Y-up, one
   root node per GLB, plain unique material names; small CPU previews into `art/preview`; short runs; then `asset.import`).

## Security

- The art agent's Python runs under the profile, and so does everything it starts. What the negative tests prove (CPU suite,
  the real sandbox with a stand-in server, the real home folder): listing `~/.claude`, opening a file in it, listing the
  Keychains and listing the home folder are EPERM; writing in the project outside `art/` or anywhere else is EPERM and
  leaves nothing; a TCP connect to a port that IS listening on 127.0.0.1 is EPERM; exec is refused. With a canary home: a
  file in `.claude` and in `Library/Keychains` that exists is EPERM, even when the project is the home folder. The tests
  never read a byte of any of those files: a "read" only opens and closes, inside the sandboxed process.
- Nothing in the lane reads the environment, a credential or the Keychain; a test scans its sources. The server's
  environment carries none of Studio's variables.
- The tools that act on the person's open Blender are never offered, and the network deny stops the server reaching it.

## Not here

The Settings page (Piece 6), the Create thread's art rows and previews from `produced[]` (Piece 4), the 20-minute cap
while art runs (Piece 6). blender-mcp's own Blender timeout is 120 s; a longer run fails inside it.
