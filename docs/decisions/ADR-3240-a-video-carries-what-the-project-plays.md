# ADR-3240: A video carries what the project plays

Status: accepted. Extends ADR-103.

## Context

A project's audio is an arrangement of clips, mixed to one buffer that the player, the analysis and the timeline all
use (ADR-103). A video took its audio from somewhere else: the file of the project's only clip. So

- a project with several clips had no such file, and its video was silent;
- a clip that was moved, trimmed, faded or turned down was put in the video whole, from its beginning, at full level.

Both render paths did this, and neither said so.

## Decision

- The video gets what the project plays. `app::RenderAudio` gives both render paths the file.
- When the project plays exactly one file, untouched, that file is passed on as before.
- Otherwise the mix is written to a temporary 32-bit float WAV, which is removed when the render ends, fails or is
  cancelled.

## Consequences

- Videos of projects with one untouched song do not change.
- Other projects' renders start a little later, while the mix is written: about 23 MB a minute at 48 kHz stereo.
- A crash during a render leaves the file in the temporary folder.
