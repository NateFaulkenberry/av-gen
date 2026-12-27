# ADR-3336: Only a person records, and recording leaves the picture alone

Status: accepted (the recorder and the block on take audio built; no control records yet)

## Context

Recording captures a room. Pressing Record during a show must not visibly disturb the picture.
The analysis carries history (beat tracker, adaptive loudness reference, character, envelopes), and a replay must start from a known state.

## Decision

**Only a person records.** Record and Stop are in Show setup and the transport bar, with a red indicator, the time, the size, the free space and the input level.
A person may map Record to a button; agents are already refused app actions.
There is no tool that records, and no agent path that opens a capture device or takes samples from one.
Tools are `take.list`, `take.get` (a summary), `take.play`, `take.stop`, `render.start {take}` and `rehearsal.run`.

**Agents cannot read a take's audio file.** `takes/*/audio.wav` is denied to every role, to file tools and to shell-style reads, including those run inside Blender and the other art applications.
The tools' path policy refuses the file, Claude's launch carries a deny rule, the art agent's read guard refuses it, and
the art applications' sandbox denies reading, writing or linking it, and refuses to clone a takes folder or the whole
project (a clone asks nothing about the files inside, and a cloned take folder is no longer named like one).

What each guard does and does not cover:

- AV Gen's own tools and the art applications' sandbox: enforced by AV Gen and macOS, by resolved path, and tested.
- Claude's file tools (`Read`, `Glob`, `Grep`) run inside Claude Code and never pass through AV Gen. For every role but
  the art agent **the only protection is the Claude Code deny rule**, and its pattern has not been proved against a real
  Claude Code.
- The art agent also has AV Gen's read guard, which refuses a `Read` of the file under any path that leads to it. It does
  not refuse a `Grep` or `Glob` of a folder that holds one; that is left to the deny rule.
- All of these know a take by its place, `takes/<name>/audio.wav`. A copy the person makes elsewhere is an ordinary
  audio file.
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
