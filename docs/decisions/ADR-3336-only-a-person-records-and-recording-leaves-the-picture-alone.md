# ADR-3336: Only a person records, and recording leaves the picture alone

Status: accepted (built: Record in Perform and the block on take audio; the take tools and rehearsal on a take are not built)

## Context

Recording captures a room. Pressing Record during a show must not visibly disturb the picture.
The analysis carries history (beat tracker, adaptive loudness reference, character, envelopes), and a replay must start from a known state.

## Decision

**Only a person records.** Record and Stop are in Perform's top bar, and Cmd+Shift+R: a plain press each way (the owner, 2026-12-28; not yet in Show setup or the transport bar).
They show a red dot, the time, the size, the free space and the input level.
A person may map Record to a button; agents are already refused app actions. The script sweep that runs every command leaves this one out.

**A take ends and is kept** when the show ends, when Perform is left, and when the app quits. It also stops itself when a write fails or the disk has under 200 MB free; under 1 GB it does not start.

**A take holds what was done in Perform**: the values the mouse or trackpad moved (the live input sliders and their Reset), at their times, and the keys already down, the pitch bend, mod wheel and channel pressure when Record was pressed. Edits outside Perform are not in it. A knob's soft-takeover or relative position at the start is not.
There is no tool that records, and no agent path that opens a capture device or takes samples from one.
Tools are `take.list`, `take.get` (a summary), `take.play`, `take.stop`, `render.start {take}` and `rehearsal.run`.

**Agents cannot read a take's audio file.** `takes/*/audio.wav` is denied to every role. The rest of a take (what was
played, and when) stays readable, so an agent can still use a take. Three things enforce it.

- **macOS**, for the art applications (Blender and the others, shell-style reads included): their sandbox denies reading,
  writing or linking the file, and refuses to clone a takes folder or the whole project (a clone asks nothing about the
  files inside, and a cloned take folder is no longer named like one).
- **AV Gen's own guard**, for Claude Code's `Read`, `Glob` and `Grep`, which run inside Claude Code and never pass
  through AV Gen's tools: the session's settings carry a `PreToolUse` hook, which runs for the orchestrator and every
  agent (`avgen agent-read-guard --takes`). It follows links, `..` and relative paths, and takes the name the disk
  stores, whatever case was typed. A `Grep` of a folder is refused when a recording is anywhere under it, unless its
  file filter cannot match one (`*.json` and the like). `Glob` answers with names only and is refused only when pointed
  at the audio itself. A call the guard cannot read or decide, a folder too large to look through (200,000 entries or
  3 s), and a guard that cannot run all refuse. The art agent's own read guard asks the same question.
- **Claude Code's deny rule**, a second layer: `Read(//**/takes/*/audio.wav)`.

AV Gen's own tools refuse the file through their path policy.

The guard costs one short process per `Read`, `Glob` or `Grep`: 25 to 50 ms measured on the development Mac, a
`Grep` of a 2,000-file folder included.

What is not covered:

- A copy or hard link the person makes elsewhere is an ordinary audio file: every guard knows a take by its place.
- The hook and the deny rule have been run against the stand-in `claude` only, never a real Claude Code. The hook
  relies on Claude Code running `PreToolUse` hooks from `--settings` for agents' calls too.
- A file the person names with `@` in their own message is read by Claude Code without any tool, so no hook sees it.

This ships in the same change as the first way to record; no take exists before that.

**If no audio input is routed, the app says so before recording starts**, not after: the take will have no sound, and a keyboard's own sound is in a render only when it is routed into the input.

**The live picture is not touched.** Two choices were compared.

| | Restart the live analysis with a 3 s count-in | Leave the live analysis alone |
|---|---|---|
| The picture at the press | levels rescale, the beat loses lock and finds it again; a count-in does not hide it, because the change is at the press | no change |
| Cost while recording | none extra | none extra |
| The replay against the night | same warm-up as the live picture after the press | cold at the take's first sample, unless the take starts earlier than the point the person counts from |

The second is chosen. A second analysis run beside the live one from Record was also considered and is not needed: a take keeps inputs, so the take's analysis is made at replay, from fresh state.
To give that fresh analysis its warm-up, the take begins at the press and holds the count-in: `setup.startAt` marks where the performance starts, 3 s later, and playback and renders begin there after stepping the 3 s before it.
The count-in shows in the operator's controls only, never in the output picture, and the transport is not restarted.
The replay's first seconds can still differ from the night's, whose analysis had heard more.

**During a show** recording is allowed. Playback, rendering and rehearsal are refused. Playing a take needs live input off, so live and recorded input never mix.

**A recording is not an edit.** Undo never deletes one. Deleting goes to the Trash. Agents have no tool that changes a take.

## The list of takes

Show setup lists the open project's takes with each one's length and state. A take cut short by a crash is finished
when the list is opened. Rename and Delete are the person's: Delete asks first and moves the folder to the Trash, and
neither works on the take being recorded. No tool an agent can call does either.
