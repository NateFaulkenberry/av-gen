---
id: modulation/external-control
title: MIDI and OSC
category: Modulation
summary: Driving AV Gen from a controller or another application, and what it can send back.
order: 35
audience: expert
tags: midi, osc, control, learn, cc, binding, clock
keywords: how do i use a midi controller; midi learn; osc address; can i control it from touchosc; midi clock sync; no midi devices
related: modulation/midi-mapping, modulation/routes, audio/beats, troubleshooting/audio-and-control
features: subsystem.control
---

# MIDI and OSC

Both live on the **Modulation** panel's Control tab. Both can either publish a signal (a
`control.<channel>` that routes then use) or write a parameter's base value directly.

## MIDI

macOS uses CoreMIDI. On other platforms there is no backend, and the status reads
*"no MIDI backend on this platform"*.

Tick **MIDI** to open. The `filter` field is a case-insensitive substring of a device name; `*` or
empty opens every source, and with the wildcard, devices that appear later connect on their own.
The status line shows the number of sources and the message count, or the error, or `closed`.

`--list-midi` prints the available inputs and exits.

### Learn and mappings

MIDI is learned, listed and edited in the **MIDI** panel: see
[MIDI mapping and Learn](help://modulation/midi-mapping). That panel keeps a scene's shipped bindings
apart from your own mappings, so editing one never rewrites the scene's defaults. The Control tab
shows how many there are and opens the panel.

### Binding kinds

| Kind | Matches | Value |
|---|---|---|
| `cc` | control change | 0 – 127 normalised, or relative steps (`encoder`) |
| `note` | note on and off, one note or a range | a gate (velocity or full), or a toggle |
| `noteEvent` | note on only | an event pulse, with or without velocity |
| `pitchBend` | pitch bend | 14-bit normalised; the centre is exactly 0.5 |
| `pressure` | channel pressure | normalised |
| `polyPressure` | polyphonic key pressure, one note or a range | normalised |
| `nrpn` / `rpn` | a decoded NRPN / RPN parameter | 7- or 14-bit normalised |
| `program` | program change | an event, or a continuous value |

A binding can specify a device (a stable id, or a name substring), a channel (or any), and a
number (or any). A binding to a parameter also carries a `range` mapping the incoming 0…1 onto the
parameter's units.

### Clock

`Clock`, `Start`, `Continue`, `Stop` and the song position never bind and never count as unmatched — they feed the
tempo tracker. While live, a clock that has a tempo drives the beat by itself, and the transport bar's
tempo does when there is none. For a loaded file, set `tempo source` to `MIDI clock` to let an
incoming clock own the tempo instead of the analysis.

**Whose clock.** By default the first device that sends a clock is followed for as long as it keeps sending, and the
Start, Stop and song position of other devices are ignored. **Clock from**, on the MIDI panel's Devices tab, names one
device instead. The choice belongs to this computer, not to the project. A device that is switched off is never
followed.

**Sending the clock from Logic Pro.** Logic has its own MIDI output for this; nothing has to be set up in macOS.

1. In Logic, open **File > Project Settings > Synchronization** and choose the **MIDI** tab.
2. On an empty row, set **Destination** to **Logic Pro Virtual Out**.
3. Tick **Clock** on that row. Leave its delay at 0 ms.
4. In AV Gen, **Logic Pro Virtual Out** is then listed among the inputs on the MIDI panel's Devices tab. AV Gen listens to
   all inputs unless told otherwise, and follows an arriving clock without being asked. If something else also sends a
   clock, choose **Logic Pro Virtual Out** in **Clock from**.

**Playing a song from a DAW.** **MIDI Start and Stop control playback**, on the Modulation tab's Control section and off
by default, is saved with the project. Start plays from the beginning, Stop pauses where it is, Continue goes on from
there, and a song position moves the playhead, counting beats at the clock's tempo. It never acts while the tempo is
live.

## OSC

OSC 1.0 over UDP, IPv4, implemented in AV Gen itself. Defaults: enabled, port **9000**, prefix
`/avgen`, direct scheme on, feedback off, feedback port 9001.

**It listens on this machine only** (`127.0.0.1`), and only in the editor (ADR-2133). A sender on the
same Mac works as before. A controller on another device (a phone or tablet running TouchOSC) needs
the editor started with `--osc-bind 0.0.0.0`, or with this Mac's address on that network. The direct
scheme sets any parameter with no password, so do that only on a network you trust; AV Gen logs a
warning and the Control tab shows the address in orange. The interface is a choice made per run,
never by a project: a `control.osc.bind` key in a project is not read.

Headless and scripted runs (`--render`, `--capture`, `--ai-script`, ...) open no OSC listener and no
MIDI input unless `--osc-port`/`--osc-bind` or `--midi` is given. `--osc-port <n>` overrides the
project's port; `--no-osc` keeps OSC shut. If the port is in use (another AV Gen session, another
program), OSC stays off for that session and the Control tab says so. The session carries on.

### The direct scheme

With **direct scheme** on, these addresses work without any binding:

| Address | Arguments | Does |
|---|---|---|
| `/avgen/param/<path>` | one number per component | set a parameter's base value |
| `/avgen/signal/<channel>` | float | set a control signal |
| `/avgen/pulse/<channel>` | optional float strength | fire a control event |
| `/avgen/state/go` | name, optional instant flag | go to a scene state |
| `/avgen/preset/recall` | name | recall a preset |
| `/avgen/preset/morph` | name, name, t | blend between two presets |
| `/avgen/transport/play` `pause` `stop` `toggle` | | transport |
| `/avgen/transport/seek` | seconds | seek |
| `/avgen/query` or `/avgen/query/<path>` | optional path | ask for a parameter's value |
| `/avgen/query/all` | | every serialisable parameter, in bundles |
| `/avgen/query/presets` | | the preset names |

So a parameter's address is `/avgen/param/orb/scale`, prefix included.

Sending a single number to a multi-component parameter writes it to **every** component.

### Bindings and feedback

A binding matches an address — exactly, or as an OSC pattern with `?`, `*`, `[abc]`, `[a-z]`,
`[!abc]` and `{foo,bar}`, matched per path segment so `/` is never matched by a wildcard. It names
which argument carries the value, an input range to map from (0 to 127, say), and a target.

With **OSC feedback** on and a feedback host set, AV Gen pushes a parameter's value whenever its
base changes. Paths written by OSC in the same frame are excluded, so a motorised controller and
AV Gen cannot drive each other in a loop, and nothing is sent on the priming pass.

Query replies go to the feedback host if one is open, otherwise back to whoever asked.
