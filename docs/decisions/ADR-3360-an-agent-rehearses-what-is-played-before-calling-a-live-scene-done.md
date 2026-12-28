# ADR-3360: An agent rehearses what is played before calling a live scene done

Status: accepted (two steps; amends ADR-3341)

## Context

An agent built a scene for an 88-key keyboard and checked every effect with its knob held at full strength. Played, it
barely reacted: whole families of effects sat in the top octaves, ordinary velocity gave about half, attacks of 100 to
500 ms outlasted short notes, and a second key on a shared knob changed nothing. None of this shows in a check that sets
values by hand.

## Decision

`rehearsal.run` plays made-up notes and knob turns into a private copy of the project and answers with what each did.
`sweep: true` presses every mapped key at velocity 64 for 150 ms and names dead keys, weak keys (under 40% of full),
neighbours that move the same targets, and second keys that nothing answers while another is held.

- **The same code as live.** The notes reach the engine where a take's do (`TakeRun`, ADR-3337), so mappings, velocity
  curves, the note model and route chains are the live ones. No take is written and no project is reloaded between frames.
- **A comparison.** The copy is played twice, with the notes and without them, and only the difference counts, so an LFO
  or a clock is not a reaction. A route's full value is what its chain gives with its input held at 1.
- **First response, not first sight.** The time to a route's output passing 5% of full is reported as `firstResponseMs`.
  Whether it can be seen is for the pictures: the strongest moment with the notes and without, and the share of pixels
  that differ. Each picture is drawn from the two seconds of playing before it, so a long phrase costs no more to draw.
- **Where it runs.** It is a render job. In Studio the copy lives in Studio's own process: it is loaded and played on the
  job's worker thread, never the frame loop, and only the two pictures are drawn on the frame loop, a slice at a time, as
  any render is. `avgen serve` and `avgen call` run it on their host thread.
- **Cost and limits.** A heavy example (Glowmere Valley 3) loads in about 3 s the first time and 1.3 s after, takes
  about 1.5 to 2 GB, and steps at 2.7 ms a frame without drawing. A job asks for 3 GB free before it loads, and says so
  when there is not. One rehearsal at a time; the copy is freed when the job ends.
- **A show stops it** (a render waits; a rehearsal does not): the job is cancelled at once. A load already under way
  cannot be interrupted; it finishes on its worker and is thrown away.
- **Warned, not blocked.** In a live project with keys mapped, `project.changes` says when the routes and mappings have
  not been swept as they are now, or when the sweep found dead or weak keys. It is judged by what the routes and
  mappings are, so an undo back to a rehearsed state clears it. The engine agent and the orchestrator are told not to
  call a live scene done while it stands. It does not block, because a rehearsal is refused during a show.

It opens no device and writes nothing of the person's: only the two pictures, inside the project folder. Mappings lose
their device filter in the copy, so a mapping learned from a keyboard is played. The controller layout kept per computer
is not read.

## Sound and whole phrases

- **The keys play over sound**, a made-up 4 s loop (the default) or a sound file in the project's folder, looped. It
  arrives where a replayed take's audio does: a capture backend that opens no device, stepped by the frame. A take's
  recording is never read, and a silent file is refused. Both copies, and both pictures, hear the same samples at the
  same instant, so what the sound moves cancels and only what the keys add is left. Routes from sound and the beat are
  not judged themselves: the live tempo is a MIDI clock or the transport, which a rehearsal does not play.
- **`phrase: "ordinary"`** is built from the project's own mappings: up to 12 keys or pads, each soft (40), hard (110)
  and held 2 s (80); rolled chords; a note with the sustain pedal against the same note without; up to 8 knobs, wheels
  and pressures moved up and down. What was not tried is named.

## Motion

The report's `motion` reads the values routes and keys drive, frame by frame, not the pictures. A **hard stop** is a
value moving steadily that is still one or two frames later: an eased stop slows first and a cut jumps, so neither is
one. **`holdsStillAfter`** says nothing driven still moves in the last 2 s, 3 s after the playing ended. Animation a
scene does on its own, which no route or key drives, is not seen.

## Pictures

Each is drawn as ordinary render jobs, one engine at a time in slices, and read on a worker: the loudest moment and
every mapped key held, each with and without the keys (share near white); one key per distinct set of targets, at most
16 and the most different first, to find changes the picture does not show, the other keys named; and 4 s at 30 fps,
small, for brightness jumps between frames and a contact sheet. Frame time is not measured: `loudest.values` is for the
performance tools.

## Time

A rehearsal of a heavy project did not finish within 90 s: four project loads, two runs of the phrase at about 4 ms a
frame, a load for every picture, and on an empty pipeline cache most of a minute of shader compiling before the first
one. It now has a budget (`maxSeconds`, 60 by default). The first run of the phrase stops between notes once a little
over a third of it has gone, and the second run plays the same length; keys and pairs never pressed are named in
`partial`. Pictures are drawn strongest moment, every key held, the clip, then hidden keys, and a picture not started
in time is named in `notDrawn`. The pair at the strongest moment is always drawn, so a slow machine can run past the
budget. The job says what it is doing while it loads, plays and draws.

## Not yet

Replaying a recorded take's notes, curves over time, scene switches, and whether neighbouring keys look different in the
picture.
