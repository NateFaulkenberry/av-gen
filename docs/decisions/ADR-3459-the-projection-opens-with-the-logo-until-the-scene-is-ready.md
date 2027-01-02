# ADR-3459: The projection opens with the AV Gen logo until the scene is ready

Status: Accepted (2026-12-31)
Amends ADR-1342 (when Start projection starts the transport).

## Context

Start projection showed the scene at once: its first drawn frame took 160 ms and more, pipelines it had not needed before
compiled while the audience watched (up to 17 s for one, 29 to 106 s for a whole scene on a Mac that had never drawn it),
and frames of up to half a second came in the first seconds. All of that runs on the main thread, and much of it cannot
be divided: opening the window, new render targets, the first measurement of the passes, uploads, a pipeline built where
it is first needed. Anything that thread draws meanwhile stops with it.

## Decision

**Start projection shows black and the AV Gen logo until the scene is ready; then the logo goes and the scene comes.**
The owner approved the look as a film. Only on Start projection: not between set list entries, and a projection that
moves to another display goes on where it was.

**The logo is a layer and a thread of its own** (`platform::OpeningLayer`). A second Metal layer above the window's own,
its own command queue, and at most two pictures waiting for the display. The pictures are drawn on the CPU
(`core::OpeningArt`) as a function of the time alone and copied by the GPU, so nothing of the logo is ever compiled or
loaded. The scene goes on being drawn and presented underneath, which is how it gets ready and how that is known.

**The thread runs in real time**, as audio threads do. Without that, 17 to 233 of 900 pictures at 4K were late beside
compiles and other work; with it, none of 3,600. It is kept from harming the audio threads: at most 6 ms a picture is
asked for, a machine that needs more gets every second picture, above 5K the blocks are drawn at half size and shown
twice as large, and the thread ends with the layer.

On a Mac's own 5120x2880 screen at 60 Hz, full screen for 50 s beside 559 compiles, GPU passes of up to 78 ms and a main
thread held up to 4 s: 7 of 3,004 pictures were late, never by more than one refresh (longest gap 33.3 ms), the longest
drawing took 4.2 ms, and the audio stand-in missed none of 18,761 blocks. That was the layer in a test program, not AV Gen.

What it costs the audio, measured with a stand-in (a real-time thread with 2.7 ms blocks, beside compiles and heavy GPU
passes at 4K): on a Mac, none of 11,257 blocks missed with the logo and none of 11,252 without. In a virtual Mac on a
busy host, 50 and 51 % missed with it and 45 and 46 % without: that machine cannot hold such a thread either way, and two
noisy pairs do not settle whether the logo adds to it.

**Ready** (`app::ShowOpening`): nothing the scene waits for is missing, and the frames'
cost is steady by the live profile's rule (the median of 20 frames within 5 %, twice; anything under 8 ms counts as 8).
A heavy, steady scene is ready. The logo is never cut short of its 4 s.

**Never stuck.** The scene comes anyway after 10 s of uneven frames, 30 s with something missing and nothing happening,
90 s on one build, or 3 minutes in all. Perform then says what is missing ("Started, 3 not loaded yet") until it is there.
Stop projection, Esc and closing the window end it at once. Leaving Perform does not stop a projection, and so not this.

**Live quality does not judge under the logo.** Those frames run beside compiles and uploads and nobody sees them, and
they took the quality down before the scene was shown. The level stays, none is remembered for the project, and the
judging starts with the scene's own frames.

**What the projection's window is drawn with is made at the start** (2027-01-02), in the background and before the scene's
own, and by the installer's preparation. It used to be made at the window's first picture, and the control window waited:
behind a scene that was still compiling it stood still for 7.5 s, and 13.3 s with shaders macOS had never seen. A window whose program is not there yet stays as it is,
and the scene does not come before it.

**The musician sees the progress, the audience does not**: "Preparing, 12 of 31" on Perform's Monitor heading, from the
counts the engine keeps.

**What starts when the scene begins to come** (half a second after the logo begins to go): the transport, if it is Start
projection that starts it, and a recording asked for under the logo. A transport that plays already is left alone. Live
input and MIDI are heard all along, by the scene underneath; a take that starts then holds the keys, the pedal and the
knobs as they stand.

A take keeps its 3 s warm-up (ADR-3336), so one asked for under the logo plays back from 3 s after the scene began to
come, and its playback does not show the fade.

**Syphon, NDI and a project's own outputs** get the same picture mixed on the main thread (`rendering::OpeningMix`). When
that thread is held up, the logo there stands still until it goes on. Sending them from the logo's thread would need two
writers to one sender and a hand-over in the middle of the fade; not done.

**A setting**, per machine and on by default: "Show the AV Gen logo" in Settings > Live picture. Off, it is black until the
scene is ready, then the same fade.

**One logo** (`core/logo.hpp`): the start's splash (ADR-3454) and this draw the same letters, bars and colors.

**Known and not done: a cue to a scene with a simulation.** One that is opened where it has steps behind it (rd-pins) takes
them all before its first picture, and the control window waits for the GPU between the parts (`Simulation::update`,
`kStepsPerSubmit`). In one sampled cue that was about 2 s of 6; frames of 3.2 and 4 s were seen in two other runs. The
steps could be spread over frames with the last picture held, which has to keep a seek the same as playing.

A measured run (`--live-profile`) has no opening. Nothing in render, export or offline output uses any of this.
