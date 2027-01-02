# Live control (milestone 1.1, ADR-021)

## Control signals

The `control` source (always present, `sources` group) publishes `control.<channel>` signals
(0..1, or event pulses) that modulation routes consume like `audio.bass` or an LFO. Channels come
from the control map's bindings, from the direct OSC scheme, or from the UI. Route them with
smoothing, curves, polarity and remap exactly like audio.

## OSC

The receiver listens on `control.osc.port` (default 9000, UDP, IPv4) on **127.0.0.1**, and only in a
session that may listen: the interactive editor, or a run started with `--osc-port`/`--osc-bind`
(MIDI input likewise: the editor, or `--midi`). What those options ask for holds for the whole run, whatever
project is opened, and is not written into any. The interface is the machine's choice, `--osc-bind
<addr>`; `0.0.0.0` exposes the unauthenticated direct scheme to the network and logs a warning. A
project cannot set it (ADR-2133). A port already in use leaves OSC closed with the reason in
`ControlHub::status().oscError`; nothing else is affected.

Direct scheme (no binding needed; prefix `/avgen` by default):

| Address | Arguments | Effect |
|---|---|---|
| `/avgen/param/<path>` | one number per component (or one for all) | sets the parameter's base value |
| `/avgen/signal/<channel>` | `f` | sets a control signal (0..1) |
| `/avgen/pulse/<channel>` | optional `f` strength | fires an event channel for one frame |
| `/avgen/preset/recall` | `s` name | recalls a preset |
| `/avgen/preset/morph` | `s` a, `s` b, `f` t | morphs between two presets |
| `/avgen/transport/play`, `pause`, `stop`, `toggle` | | transport |
| `/avgen/transport/seek` | `f` seconds | seek |
| `/avgen/control/reset` | -- | every control channel back to its rest (ADR-1612) |

Bindings (`control.osc.bindings`) map any address or pattern (`/fader/*`) and argument index to
a control channel and/or a parameter with an input range (`inMin`/`inMax`, e.g. 0..127) and a
parameter range (`min`/`max`). `event: true` fires a pulse instead of setting a value.

### Query and feedback

| Address | Arguments | Reply |
|---|---|---|
| `/avgen/query` (or `/avgen/query/<path>`) | `s` path | `/avgen/param/<path> f…` (base components) |
| `/avgen/query/all` | | one `/avgen/param/<path>` per serialised parameter, bundled in chunks of 50 |
| `/avgen/query/presets` | | `/avgen/presets s…` (preset names) |

Replies go to `control.osc.feedbackHost:feedbackPort` when a host is set, otherwise back to the
sender's address and port (`OscMessage::sender`). With `control.osc.feedback: true` and a host
set, every parameter base value that changed since the previous frame (UI, presets, cues,
MIDI bindings) is pushed as `/avgen/param/<path>` once per frame; changes that arrived through
OSC in that frame are not echoed back, so a controller and the app cannot loop. The push
compares against a per-path cache, re-primed whenever the map is applied.

## MIDI

All connected sources are opened (`control.midi.filter` narrows by name; new devices connect
automatically). Bindings match `kind` (`cc`, `note`, `noteEvent`, `pitchBend`, `pressure`,
`program`), `channel` (-1 = any), `number` (-1 = any) and `source` (substring); `toggle` makes a
note flip 0/1. Values are normalised to 0..1, then mapped to the target's `min..max` when the
target is a parameter. The Control tab shows the last message received and can bind it to a
channel or parameter ("learn").
About once a second the open inputs are also compared with the system's sources, so a device whose arrival was
missed, or whose first connection failed, is still connected (ADR-3370).

**Soft takeover (pickup, ADR-1606).** `"pickup": true` on a binding (or on `control.midi` for every
continuous binding: `cc`, `pitchBend`, `pressure`) keeps a knob from jumping a parameter something
else moved -- a preset recall, a scene state, a project load, the UI. The knob is ignored until it
reaches the parameter's current value (within 2% of its range) or passes through it, then it
follows; if the parameter moves under it again, it lets go again. Control-signal targets have
nothing to take over from and ignore it, unless the channel declares a rest (below). The hub counts the held moves
(`pickupHeld`).

**Channel rests (ADR-1612).** A continuous channel can declare the value it holds until its knob first moves:
`"channels": [ { "name": "glow", "rest": 0.5, "pickup": true } ]` in the control block. Undeclared channels rest at 0,
as before. A knob that should cut as well as boost rests at 0.5 and is read through a `bipolar` route (0.5 -> 0, 0 ->
-1, 1 -> +1), so the scene looks as authored until the performer touches it. Every channel returns to its rest when a
project loads and on `<prefix>/control/reset`. With `"pickup": true` on the channel (or a pickup binding, or
`control.midi.pickup`), the rest is something to take over from: the knob is held until it reaches the channel's value,
then follows; after a reset it lets go until it comes back.

### MIDI clock as the tempo source

System real-time messages (Clock at 24 ppqn, Start, Continue, Stop) and the song position pointer never bind or count as
unmatched; they feed `control::MidiClockTracker`. The tracker reports the tempo (the slope of a straight line fitted to
the times of the last 192 ticks, tick number against time; ticks far from the line, such as a late burst, are left out;
when the newest ticks leave the older ones' line the older ones are forgotten, or one tick is counted as lost and the
rest move up a number), a steady number for the screen (held until the estimate moves by more than its own doubt), the
beat phase (extrapolated between ticks from the frame time), the beat count since Start and a running flag (Stop, or two
seconds without a tick, clears it; a device that sends clocks without a Start free-runs). After eight beats, clocks up to
5 ms early or late are shown within 0.5 BPM at 60 to 200. A tempo step is followed within about three beats (small steps
under heavy jitter are the slow ones; large ones take under one); a ramp is followed a beat or two behind. Messages
without a timestamp use the engine's frame time.

While live (a live audio input, or a live project with no song loaded) there is no choice to make
(ADR-3359): a clock that is arriving and has a tempo drives `beat.*` (running or not, so a Stop from
a sender that keeps its clock going changes nothing), and otherwise the transport's tempo does, 120
when none is set. The beat keeps its place when one hands over to the other; a Start or Continue
puts it at the sender's position, as does a song position followed by Continue. Nothing detects a tempo from the input.

The player's own tempo and beat: the transport's tempo (typed, or tapped with **Tap**) and **Beat 1 now**, both in Show
setup and Perform, on the transport bar and as app actions (`tempo.tap`, `tempo.beat-one`). The first tap of a run is
beat 1; a wait over two seconds starts a new run. While a clock drives, Tap does nothing and Beat 1 now moves the bar by
whole beats, so the beat stays on the clock. Takes record both.

One device's clock is followed: this machine's choice (`live.midiClockDevice` in the app settings), or else the first to
send until it goes quiet for half a second. With `control.midi.transport: true` (off by default, never while live),
Start plays from the start, Stop pauses, Continue resumes and a song position seeks.

For a loaded file, `Engine::setTempoSource(TempoSource::MidiClock)` (project
`control.tempoSource: "midi"`) makes `beat.*`, the `SourceContext` tempo fields and the timeline's
beat clock follow the MIDI clock while it is running and has a tempo; with `"analysis"` (default) the
song's analysed grid drives them.

## Project JSON

```json
"control": {
  "tempoSource": "analysis",
  "osc": { "enabled": true, "port": 9000, "prefix": "/avgen", "direct": true,
           "feedbackHost": "", "feedbackPort": 9001, "feedback": false,
           "bindings": [ { "address": "/fader/1", "signal": "fader1" },
                         { "address": "/xy", "argIndex": 1, "parameter": "orb/scale", "min": 0.5, "max": 3.0 } ] },
  "midi": { "enabled": true, "filter": "*",
            "bindings": [ { "kind": "cc", "channel": -1, "number": 1, "signal": "mod" },
                          { "kind": "noteEvent", "number": 36, "signal": "kick" },
                          { "kind": "note", "number": 40, "toggle": true, "parameter": "post/bloom/enabled" } ] },
  "channels": [ { "name": "mod", "rest": 0.5, "pickup": true } ]
}
```

A save writes only the fields that differ from these defaults (ADR-2133), so a project that never
touched live control has no `control` block. `bind` is not a project key; one in an older file is
reported and not read.

## Live audio input

`--input [name]` (or the transport's input selector) opens a capture device instead of a file;
`--list-audio-devices` and `--list-midi` enumerate. Analysis and signals run
unchanged, the beat clock is the live one above; the render clock is the wall clock and there is no transport. The input gain is the
`audio/inputGain` parameter.

## Testing

Everything above is testable without hardware: OSC through loopback UDP, MIDI through
`MidiInput::inject` (bytes) or a CoreMIDI virtual source on macOS, control maps as pure
functions, and the engine integration through `ControlHub::injectMidi/injectOsc` (an injected
OSC message may carry a `sender` so query replies travel over real UDP to a test receiver; an
injected `0xF8` clock stream at a fixed frame rate gives an exact tempo).
