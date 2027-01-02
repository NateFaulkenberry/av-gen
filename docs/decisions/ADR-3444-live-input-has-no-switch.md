# ADR-3444: Live input has no switch

Status: accepted. Amends ADR-1025, ADR-1088 and ADR-3320.

## Context

Show setup had "Live sonic input > Enabled". With the audio and MIDI lights working, a performer expects to be ready,
and was not: the scene ignored both until the box was ticked. The owner approved removing it (31 December).

## Decision

1. **No checkbox.** A project with no song (no audio clip) has its live signals on in the live editor, whether or not it
   says `sonic.live`. That is signals only: opening it opens no device, asks for no microphone and starts no transport.
2. **A project with a song plays its song** until the person opens an audio input (the song has always gone silent
   then), which turns the live signals on; "(none)" turns them off and gives the song back.
3. **Go live asks one question of a song project**: "The song" or "My live input". Preselected: an input opened this
   session, else the last answer for this project, else `sonic.live`, else the song. The answer is kept in this
   machine's settings by project path. It never blocks.
4. **A show opens what it needs and puts it back**: the saved audio input and MIDI device, and the transport. Projecting
   a project with no song does the same; a song project that is only projected keeps what it is doing. Leaving restores
   the input, stops a transport the show started and writes nothing to the project: the show's MIDI device is held
   beside the control map, not in it.
5. **A missing input or a refused microphone does not stop the show.** Show setup and Perform say which; MIDI still
   plays.
6. `sonic.live` still means an endless transport, the saved inputs opened when the project opens, and the default answer.

The reader of a project's notes file (`src/sonic/notes.*`) is unchanged; the interface no longer mentions it.

## Consequences

A song project that is not made live has no way to react to live input outside Perform except by opening an audio input
(or `--live`). A project with no song no longer plays its notes file's `notes.*` in the live editor: the keys do.
Offline renders never turn live input on. Takes record whether live input was on and replay as before.
