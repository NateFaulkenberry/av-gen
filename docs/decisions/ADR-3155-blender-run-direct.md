# ADR-3155: blender.run starts Blender itself, so a run is no longer cut off at 120 s

Status: accepted

## Context

`blender.run` (ADR-2419) went through blender-mcp's `execute_blender_code_for_cli`, which runs
`blender --background <blend> --python-expr <wrapper>` with a hard-coded 120-second limit (`_CLI_TIMEOUT` in its
`blender_cli.py`). blender-mcp is not ours to change. Rigging, baking, simulations and large scenes need longer, and the
agent was told to split everything into 2-minute runs (the wording added with the line-numbered errors).

The bridge added nothing to a `blender.run` that Studio could not do: its `synced_blend_for_cli` asks a running
interactive Blender on localhost whether the file is open with unsaved changes, which inside the art sandbox (no network,
`BLENDER_MCP_PORT=1`) never answered, so the file on disk was always opened.

## Decision

Studio runs Blender itself for `blender.run`, as it runs hython for `houdini.run`. The other Blender tools (the .blend
summaries and the three doc searches) stay on blender-mcp: they are short.

- **The command.** `sandbox-exec -f <control>/blender.sb <Blender> --background --factory-startup --disable-autoexec
  --offline-mode --python-exit-code 1 [<blend>] --python <control>/run-N/run.py`, in a process group of its own, stdin
  `/dev/null`, stdout and stderr into a pipe Studio drains (the last 64 KB kept in memory). Blender's bundled Python without
  the system environment, no startup file, no user add-ons, no auto-run of scripts in a .blend, Blender's own online access
  off. The environment is built from nothing: HOME, TMPDIR and Blender's user folders in the scratch folder, PATH, LANG,
  PYTHONDONTWRITEBYTECODE, PYTHONNOUSERSITE.
- **The wrapper.** `run.py` is the bridge's wrapper as a file: an empty scene (`read_factory_settings(use_empty=True)`) when
  no `blendFile` is named, the job (`job.py`: prelude, the script run so an error names its line, the result and source
  epilogues, all unchanged) executed in a fresh namespace holding `result = {}`, `result` checked to be a dict, and
  `{"ok": true, "result": ...}` or `{"ok": false, "error": ...}` written with `default=repr`.
- **The result comes back in a file, not on stdout.** Blender's own output and the script's prints share stdout; a file keeps
  the result apart from the log, so the log can be capped hard without losing the result. The file is in a new folder made
  by `mkdtemp` in the scratch folder and held open by Studio, and it is read as untrusted: no symbolic link, one link only (no
  hard link to a file Studio could read), regular, at most 4 MB.
- **The control folder.** Studio's files for the runs (both sandbox profiles, each run's `run.py` and `job.py`) are in
  `<temp>/avgen-artctl-<pid>-<n>`, beside the scratch folder; a run reads it and never writes it, so no run can change the
  profile, wrapper or job of the next. The direct profile names only Blender: a run can no longer execute or read
  blender-mcp's launcher and interpreter.
- **The source .blend.** The saved scene is copied into `art/src/blender/<asset>.blend` through no link: read as the result
  is, written only when `art/src` and `art/src/blender` are real folders (opened without following a link), into a new file
  renamed over the old one.
- **The limit.** `ArtLaneConfig::runTimeout` (10 minutes) a run, `timeoutSeconds` (10 to 1800) asks for more, capped at
  `maxRunTimeout` (30 minutes). Past it the group is killed and the call refused `BUSY`: "'blender.run' ran past N s and
  was stopped", with the advice to split very long work over runs or ask for more time. Stop and a starting show kill the
  group at once, as before. Claude Code's idle timeout for a tool call is already off (ADR-2391).
- **Unchanged for the agent.** The prelude and its helpers, the `_avgen_value` wrapping of a non-dict `result`, the produced
  files, the kept source, the line-numbered errors (now without blender-mcp's "Error executing tool ...: Blender error:"
  prefix), the 32 KB output cap and the 4,000-character error cap.
- **Availability.** blender-mcp is still required for the lane, for its other tools; a blender-mcp without
  `execute_blender_code_for_cli` no longer turns the lane off.

## Consequences

- A run may last 10 minutes, 30 on request, instead of 2. The tool description and the art-handoff skill say so.
- Stricter: the run's sandbox is narrower (Blender only); the profiles are out of the run's reach (before, `sandbox.sb` sat
  in the writable scratch folder and Studio's next write of it would have followed a link the run left there); the source
  copy no longer follows a link the run leaves in place of the saved scene or of `art/src`; the empty .blend the bridge
  opened, also in the writable scratch folder, is gone; Blender's log is bounded.
- With no `blendFile`, `bpy.data.filepath` is empty (the bridge opened a file in the scratch folder).
- Not changed: a process of a run that leaves its process group (`setsid`) outlives a cancel; the Houdini lane reads its own
  `result.json` from its scratch folder with a plain open and is to be brought in line separately.
- Tests: the stand-in plays Blender run directly (`--python run.py`); the CPU suite covers the result, the error line,
  produced files, the source, the cancel of the group, the limit and `timeoutSeconds`, a 125 s run, the planted links and
  the control folder; every negative sandbox test runs against the direct path; a real Blender run of about 150 s passes.
