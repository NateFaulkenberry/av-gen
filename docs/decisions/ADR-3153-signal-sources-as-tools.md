# ADR-3153: Signal sources are engine API tools: `signal.create_source`, `signal.set_source`, `signal.remove_source`

Status: accepted

## Context

In the owner's warm-up the engine agent wanted a flickering fire light. It found "no noise or LFO signal" and keyed the
brightness by hand. The engine has them: the control panel's Sources tab adds `lfo`, `envelope`, `noise`, `random`,
`timeline` and `macro` sources, `signals::SourceRack::create(kind, name)` makes them, and the project saves them
(`sources`, `app::sourcesDocument`: kind, name, settings and parameter values). The API only read signals (`signal.list`)
and routed them (`modulation.*`); nothing made a source, so a flicker could not be built as a source and a route.

## Decision

Three tools in the `signal` domain (`src/ai/signal_source_tools.cpp`), the same shape as the `modulation` tools: one undoable
project edit each, class `rebind`, held during a show (`paused`), since API level 4.

- `signal.create_source {kind, name, settings?, parameters?}`: `kind` is one of the six the control panel offers. `name` is
  lower-case letters, digits and `_`, and unique across all sources (parameter paths are `sources/<name>/...`, so two
  kinds sharing a name would share parameters). `settings` are the kind's own (an LFO's `shape`, a noise source's `seed`, an
  envelope's `trigger`, a timeline's `keys`, `mode`, `loopLength`, a macro's `knobs`); `parameters` are its parameters
  (`rate`, `phase`, `smoothness`, `attackMs`, ...). The result is the source as `signal.list` shows it, with `outputs`:
  the signal names a route reads.
- `signal.set_source {name, settings?, parameters?}`: changes what is named; the rest stays. A refused change leaves the
  source as it was.
- `signal.remove_source {name, removeRoutes?}`.
- `signal.list` gains `sources`: each source's kind, name, outputs, settings and parameter values (`editable` is false
  for the sources the engine keeps for MIDI, the beat grid, effects and the interpreter, which the tools do not touch).

The tool description lists every kind with its settings and each parameter's range and default. The ranges are read from a
source made and attached to a scratch parameter set, so they come from the classes and cannot drift from them; a
test pins the description to them.

### Refusals

Nothing is clamped or guessed. An unknown kind, a name that is not usable or is taken, a setting or a parameter the kind
does not have (the refusal lists the ones it has), a value outside a parameter's hard range, a malformed setting, and a
trigger signal that does not exist are each refused with the field named and nothing changed: the checks run against a
scratch source before the project is touched.

### Seeding and the seek

A noise or random source is seeded. Left unspecified, the seed is FNV-1a of the name: a name gives the same seed on every
run and machine, and two sources do not wander in step. A noise, LFO or timeline source is pure in time (ADR-901), so a
route on it is replayed on a seek and lands on the value a play has; a random or envelope source integrates the events before it, so a seek starts it over. The tool description says
so and recommends noise for a flicker.

### Removing a source that routes use

Refused, naming the routes (`route 3 (noise.flicker -> lights/fire/intensity)`), unless `removeRoutes: true`, which
removes those routes with the source in the same undo step. A silent cascade would delete work the agent did not
mention; a source removed under live routes would leave routes bound to a signal that no longer updates (the bus keeps a
signal's last value), which is the "does nothing, says nothing" failure the route audit exists for. The explicit flag
keeps the common case one call. Routes a procedural graph or an entity owns are never removed (the tool refuses even with the
flag), and a source another source is triggered by is refused with no flag, since removing it leaves that source silent.
A route that writes to the source's own parameters counts as using it.

### Undo

The history entry is the source rack and the routes together (`EditCapture` already measures both), so one call, or
one request, undoes to the rack and routes it found. The label of a call outside Studio's request is the tool's title
("Add a signal source").

### Agent text

The engine agent's role prompt and the scene-authoring skill say that a value which flickers, pulses, wobbles or breathes
is a source and a route (`signal.create_source`, then `modulation.create`), never keys set by hand.

## Consequences

- The control panel and the tools share one rack: an agent-made source shows in Advanced > Modulation > Sources
  (Studio E2E `modulation.agent-made-source`), and a project saved with one reloads it.
- The API catalogue gains three tools and `signal.list` an output field; `tools.md`, the catalogue, and Studio's generated
  tool ids are regenerated.
- Not covered: the engine's own source kinds (`control`, `beatgrid`, `publish`, `signal`, `interpret`); a timeline source's
  keys are written whole, not key by key; a removed source's signals stay declared on the bus with their last value (the
  bus has no removal), as they do when the control panel removes one.
