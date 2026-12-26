# ADR-3353: The screen saver is blocked only during a show

## Context

The Mac's screen saver never started while Studio was open. SDL blocks it, and display sleep, for as long as video is
running unless told not to, and nothing here told it. The person wants it blocked only while a show is being performed.
The same block had also been keeping the Mac from idle sleep during long renders and assistant requests.

## Decision

`platform::PowerPolicy` decides once a frame; `platform::PowerHost` makes the calls.

- Video starts with the screen saver allowed (`SDL_HINT_VIDEO_ALLOW_SCREENSAVER`).
- **A show** (Perform, performance mode, an output or projection window, a Syphon or NDI share) blocks the screen saver
  and display sleep. It is allowed again on the first frame the show is over, however it ended.
- **Work** (a render job, the Director's stills, an assistant request that is not waiting for the person) and a show
  hold an `NSActivityUserInitiated` activity: no idle system sleep, no App Nap. The display may sleep.
- **Playing a MIDI device** counts as being there, like the mouse, declared at most every 30 seconds. Notes,
  controllers, pedals, wheels, pressure and program changes count. The clock, transport and injected MIDI (tests,
  tools, the assistant) do not. A virtual port another program sends notes through cannot be told from a device.
- A frame that gets no picture to draw into still pumps the assistant and steps render jobs, so a covered window
  cannot stop them.

Headless runs (`avgen serve`, `avgen call`, `--render`) never started video, so they never blocked the screen saver and
are unchanged.

## Consequences

Renders and assistant requests with the screen saver over the window have not been measured: starting the screen saver
is the person's to do. Under Fifo a covered window may be given pictures more slowly, and a render steps once a frame.
