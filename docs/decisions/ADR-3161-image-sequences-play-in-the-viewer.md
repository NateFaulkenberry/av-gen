# ADR-3161: An image sequence plays in the results viewer, and a note's go-to shows its clip

Status: accepted. Amends ADR-2730 (the viewer plays a clip).

## Context

An agent renders a clip to look at as numbered images (`render.start` with `output: png`), not as a video. Those results are
`kind: sequence` cards with no video file, and the rail only offered a card for selection when it was a still or a video clip.
A person with a note on one clip could therefore not select the clips generated after it: the viewer stayed on the noted clip
because no other card answered a click. Separately, a note's "Go to time" moved only the project's transport and never showed
the note's clip.

## Decision

- `assets::openClipReader` opens what the clip player is given: a video file as before, or any one frame of an image sequence
  (a PNG whose name ends in digits). The frames are the folder's files with the same name and digit count, in order, at the frame
  rate the sequence's `avgen-render.json` records (30 when it records none). The player, the transport, the slider, frame
  stepping and notes on a frame work on it unchanged.
- A sequence result card carries its first frame as `video` (and `sequence = true`); it is selectable, plays, and takes notes like
  any clip.
- "Go to frame" and "Go to time" on a clip note show the note's clip as A when another result is shown, and leave it paused on the
  note's frame (`ResultViewer::seekClip` pauses before it seeks). A time note made while a clip is shown is on that clip, at its
  playhead; a time note made on the timeline still moves the transport.

## Tests

Studio E2E `regress.note-does-not-hold-viewer` (a clip with a note, then a clip rendered as images: its card shows and plays it,
and the first clip's note stays) and `regress.note-go-to-clip` (Go to frame and Go to time with another clip playing).
