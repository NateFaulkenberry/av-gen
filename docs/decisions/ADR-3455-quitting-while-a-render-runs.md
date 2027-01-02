# ADR-3455: Quitting while a render runs asks first, once

Status: Accepted

## Context

Quitting stopped a running render without a word. A video render that is cut short is removed by its writer, so all of
its work was lost. The Render page's queue lives in memory and went with it. macOS log-out and shut-down arrive as the
same quit event as Cmd-Q, so any question asked on quit would hold the system up.

## Decision

- A quit (Cmd-Q, File > Exit, the window's close button, the Dock, an update's restart, a signal) asks when it would cut
  a render short: any job of the person's, running or queued, the Render page's queue, and anyone's `render.start` that
  writes a sequence or a video. Another client's single capture and a rehearsal are not asked about: they are a
  moment's work.
- It is the unsaved-changes question, extended: one dialog for both. The main button keeps rendering, and Return, Escape
  and the close mark do the same. Only the quit buttons lose work. The dialog follows the render count while it is up.
- A quit that macOS marks as a log-out, restart or shut-down (the reason on its quit Apple event) asks nothing. Unsaved
  work is written to the recovery copy (ADR-3351), with autosave off too, and the app exits.
- A job that starts writing a sequence or a video removes an earlier `avgen-render` manifest at the same place, so that
  an interrupted render leaves nothing that lists its output as finished.

## Consequences

- Frames of an interrupted image sequence stay on disk, unlisted; an interrupted video is removed, as before.
- A `kill` of a Studio that is rendering now waits for an answer, as one with unsaved changes already did.
- The "GPU stopped drawing" alert still quits as before: no render can go on by then.
