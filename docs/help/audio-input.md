---
id: audio/input
title: Audio Input
category: Audio
summary: Loading a file or listening to a device, and what AV Gen does with the samples either way.
order: 20
tags: audio, input, file, device, microphone, gain
keywords: how do i load music; can i use a microphone; which audio formats work; live input; no sound
related: audio/analysis, audio/beats, troubleshooting/audio-and-control
features: command.file.open-audio
shortcuts: transport.play
parameters: audio/inputGain
---

# Audio Input

There are two sources of sound, and they feed the same analysis, so nothing downstream can tell
them apart.

## A file

**File ▸ Open Audio...** or dropping a file on the window.

The whole file is decoded into memory at load. Decoding is miniaudio's, at the file's own sample
rate and channel count; WAV, FLAC and MP3 are its built-in decoders. AV Gen then mixes to mono by
averaging the channels. The one stereo measure is `audio.width`, from the first two channels.

Loading a file also runs a **whole-track analysis** in a single pass, taking roughly a tenth of a
second for a few minutes of audio. This happens in live playback as well as for offline renders,
because the musical-structure fold needs to see the whole track at once.

## A live device

Available in the live editor only. In **Show setup**, the **Sound in** card lists the capture devices under
**Input**, rescanned every few seconds, with the level, the sample rate and the dropouts so far.

Devices are matched by a case-insensitive substring of their name, first match wins; an empty name
means the system default. From the command line, `--input` alone opens the default device and
`--input <name>` matches a substring. `--list-audio-devices` prints what is available and exits.

There is no switch for live input. A project with no song always reacts to your audio and MIDI inputs, in Show setup
and in Perform. A project with a song plays the song until you open an audio input in Show setup: the song goes silent
and the scene reacts to you, and choosing **None** gives the song back. **Go live** asks what such a project should
react to, **The song** or **My live input**, and remembers the answer for that project on this Mac. Leaving Perform puts
everything back as it was.

A live input is analyzed at the device's native rate, mixed to mono in the capture callback. There
is **no whole-track analysis** for a live input, because there is no finite track — which is why
beat tracking behaves differently. See [Beats and tempo](help://audio/beats).

> [!NOTE]
> Only capture devices are enumerated. AV Gen does not list output devices and cannot listen to
> system audio without a loopback device installed at the operating-system level.

## Stems: analysing the parts of a mix

A project plays one mix. Beside it you can add **stems** -- the drum, bass or synth bounce of the same song -- which
AV Gen analyses but never plays: open **Audio...** on the Sequence strip and use **Stems (analysis only)**. Each stem
publishes `stem.<key>.*` (level, onset, the bands and the onset's register), so a route
can follow the bass alone while the picture still plays the whole song. See the [Signal Reference](help://audio/signals).

- **The role** says what the stem is: **drums**, **bass**, **synth**, **vocal** or **other** (the default). Every
  role publishes the same onsets, levels and register; none names an instrument. `role.<role>.*` follows the first
  active source of each role, so a scene that reads `role.drums.onset` works whatever the drum stem's key is. AV Gen
  never guesses the role from the key or the audio.

- **The key** (`drums`, `synth_lead`) is the signal name. It is made from the label once and kept: rename the label
  freely; change the key only if you mean to move every route on it.
- **Offset** is where the stem's first sample sits on the timeline, in seconds. Stems bounced from one session start
  together and need 0. AV Gen never guesses an offset from the audio; matching lengths are not proof of alignment.
- **Formats** are the decoder's: WAV (16/24/32-bit, float), FLAC, MP3. A stem may be at another sample rate than the
  mix; it is analysed at its own (nothing is resampled).
- **Problems** are listed on the stem and in the project warnings, naming the file: a file that will not decode, a
  silent file, damaged samples, a stem shorter or longer than the mix. Outside a stem's span its signals read 0.
- **The stem-set check** compares the stems with the mix when the project loads: their sample rate and channels
  (said, not a problem), how closely they sum to the mix, and whether each one lines up. A stem that matches the mix
  best some milliseconds off its offset is a warning that names the offset that aligns it; AV Gen does not change it
  for you.

## Several sources from one interface

On an interface with more than two inputs, Show setup lists every input channel under **Sound in**,
**Separate channels**, with a meter. Tick a channel to analyse it on its own as `stem.<key>.*`, beside the main mix; name it
(Drum bus, Bass DI); tick **Stereo** to treat it and the next channel as one stereo source; set its **Role** (drums on the drum bus: the role is what
`role.drums.*` reads; no source names an instrument, so there is no kick, snare or hat signal). The map is remembered for that interface on this machine.

AV Gen cannot know what is plugged in: the drum bus is only on input 1 if your mixer sends it there. Give each
part its own physical output on the mixer (a group or aux bus, pre-fader if the main fader should not change it) and
cable it to its own interface input. A stem key used offline (`drums`) works live when an input has the same key, and
anything read by role (`role.drums.*`) works live when an input has that role, whatever its key.

When the interface is unplugged the card says **Disconnected**, its sources read 0, and nothing else is opened in its
place; it is reopened when it comes back. `avgen --list-audio-devices` prints every device's channels per stream;
`avgen --input-meter <device>` prints each input's level once a second -- move a signal from input to input to see
which channel answers.

> [!NOTE]
> With no channels ticked, an input is one mix exactly as before. Channels are only captured separately once one is
> ticked.

**Gain** (the last column) trims one source before it is analysed, -24 to +24 dB, on top of Input gain. Use it to lift
a quiet channel over the gate and into the onset, drum and beat detectors. It does not make that source's levels
bigger: those read against the source's own loudness. A stem has the same **gain** in the Stems section (a change
analyses the stem again).

## Feeds: the beat and the response from a source

By default the beat clock (`beat.*`, bars, `music.*`) and `response.*` follow the main mix. **What follows which sound** in
Show setup's **Sound in** card, and the **Feeds** row under the Stems section, let a source drive them instead:

- **Beat**: for a loaded song, the beat clock from this stem. A clean kick or drum bus gives a steadier grid than a
  full mix. While live the beat comes from a MIDI clock or the transport's tempo, never from a source.
- **Hits**: `response.low` and `response.onset` (their envelopes and the onset register) from this source. From a drum
  bus, the bass line in the mix no longer fires `response.low`.
- **Levels**: `response.bass`, `level`, `levelSlow`, `intensity`, `sustain`, `transient`, `flux`, `mid` and `high`
  from this source, read against its own loudness. Use a sustained source (a bass, a pad, the mix): a drum source makes the levels pulse
  with every hit. For one level per part, read that part's own `role.<role>.level` instead.
- **History**: what spectrum and onset fields hear (Resonator, the generative fields): this source's spectrogram and
  onsets instead of the mix's. Every source's onsets, a drums source's included, land on the row of their register
  (low, mid, high). The beat stays the mix's.

Each list offers the roles first (**role: drums**: the first source of that role, whatever its key), then every key.

Every route keeps working: a route on `response.low` now follows the drum stem's low attacks. A source a feed uses
gets the hits analysis automatically. A fed source that goes quiet, or a stem outside its span, feeds nothing. It is
not swapped for the mix. The same key works offline (a stem) and live (an input source with that key). The choice is
saved in the project as `"feeds"` (see `docs/audio.md`); a role is saved as `"role.drums"`.

## Input gain

The parameter `audio/inputGain` scales the incoming signal. Default 1.0; the slider runs 0 to 4 and
the hard limit is 8. Each input source also has its own **Gain** (above).

## The transport

In the **Edit** workspace's transport strip: **Play**/**Pause**, **Stop**, a seek bar, loop, rate and a volume slider. The
whole block is disabled when there is no audio.

| Key | Does |
|---|---|
| `Space` | play or pause |
| `Left` | seek back five seconds |
| `Right` | seek forward five seconds |

To loop a section, turn the loop on with ⟳ or `L` and set its range; see
[Transport](help://sequencer/transport).

## Recording a take

A take is what you played: the input's sound, every MIDI and OSC message, and what you moved in Perform. It is kept
beside the project, in a `takes` folder, so it can be watched again or rendered at full quality.

**Record** and **Stop** are at the top of Perform (Cmd+Shift+R). A take starts with a three second count-in, ends when
you leave Perform, and stops by itself before the disk fills. With no audio input the take records no sound of its own, and the
project's song is what it is heard with.

**Takes**, beside Record, lists the project's takes without stopping the show; Show setup has the same list. It cannot be
opened while a take is being recorded.

- **Play** leaves Perform and shows the take in Studio with the sound of that night: what the input recorded, or, with no input, the
  project's song. Stop, Escape or Space end it. Live input is off while it plays.
- **Render...** leaves Perform and opens Render with the take chosen: set the size (up to 3840 x 2160) and render. The video sounds as
  the night did: the recorded input, or, with no input, the project's song where it was playing. If an instrument's
  sound arrived after its notes, **Sound offset** moves the sound earlier.
- **Rename** and **Delete**. Delete moves the take to the Trash.

A take plays on the project as it is now, so a changed scene answers the old playing. It does not keep the picture:
quality, size and frame rate are those of the playback or the render. A switch to another project during a take is
replayed, and needs that project to be where it was.

## With no audio at all

Every `audio.*` signal reads 0, and the Analysis panel shows *"no audio loaded (drop a file on the
window)"*.

One subtlety worth knowing: once at least one analysis frame has been seen, a render frame that
brings no *new* analysis leaves the continuous values where they were rather than zeroing them.
Pausing a track therefore freezes `audio.bass` at its last value instead of dropping it to silence.
Only the onset event is cleared.
