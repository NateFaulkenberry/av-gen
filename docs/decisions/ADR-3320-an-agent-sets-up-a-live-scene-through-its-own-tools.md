# ADR-3320: An agent sets up a live scene through its own tools

Status: accepted

## Context

An agent could build a scene that follows live sound and MIDI only in part. `document.patch` refuses `/sonic` and `/control`, so it could not make a project live, map a knob or declare a control channel.
Routes from `response.*` and `notes.*` were accepted and reported `live` in a project where nothing can ever move them.

## Decision

Dedicated tools, not two more patchable blocks: `project.set_live_mode`, `midi.list_mappings`, `midi.add_mapping`, `midi.set_mapping`, `midi.remove_mapping`, `midi.set_channel` and `midi.remove_channel`.

Playing a scene from a keyboard needs one mapping and a few routes for each of 88 keys. `midi.add_key_mappings` maps a note range, each note to the target its number names, and `modulation.create_many`
takes a list of routes. Each is one call, one undo step and all or nothing; the second answers with counts and only the routes that are not live, because an answer listing hundreds of live routes is
of no use to the caller.

A patch of `/control` would have had to police, field by field, the OSC settings, the device filter, app actions and the person's own mappings, and a patch of `/sonic` would open every setting of the
Sonic character. The engine already does this for the shader layers and the creative direction: the block is restored by the snapshot and by Studio's history, and only its own tools write it. So
`sonic` and `midiMappings` are two more such blocks, written by the writers a save uses and read by the readers a load uses. `midiMappings` holds the project's and the scene's mappings and the declared
channels, and nothing about devices, OSC, the scene's built-in mappings or the controller rig, so no restore can change those. The devices are not closed or reopened.

Whose a mapping is. A mapping the assistant makes carries `assistant`, a fingerprint of the mapping as written. Editing, re-learning, duplicating or switching it changes the mapping and not the
fingerprint, so it is then the person's, however it was changed. A new or changed mapping that would stop one of the person's applying is refused and names it, unless the call lists its id in
`replaces`. Changing or removing one by id is that request. The rig, app actions and device filters are refused.

The person edits mappings in the MIDI panel outside the edit history. An undo or redo of an assistant's step therefore moves only the mappings and channels that step changed, and a rollback keeps the
person's later mappings.

Live input switched on by an edit is signals only. `Engine::liveSonicFromEdit` marks it, and the app then opens no capture device, chooses no MIDI input and starts no transport. A person's own switch
(Show setup, opening a live project, `--live`) does all three, as before. Agents attached to Studio are not offered `project.open`.

Liveness. `response.*`, `sonic.*`, `timbre.*` and `notes.*` move only from live input, or from the project's `sonic` block over its song or notes. A route from one that cannot run is `dead` and says
that `project.set_live_mode` fixes it; in a live project that is not being played (a headless session, a render) it is a `hazard`. `signal.list` gives the same reason as `cannotRun`. The bind during a
load says nothing about them, because the song is not installed yet.

A held note on a keyboard has two rules. A press and release that arrive within one frame show for that frame: the gate closes on the next. And the value a key writes is the key's, not the author's: while a
key is held, a save, an autosave and the edit history take the value the parameter had before the key went down, the same way they leave out what a cue has written. The value from before is kept rather
than the mapping's bottom value, which could differ from what the person chose. What is on screen does not change. A value set by hand while the key is down is the person's and is kept.

Somebody else may set that parameter while the key is down: an agent, the panel, a cue, a scene state. That value is theirs. The release writes only the components that still hold what a mapping
last wrote, and a save records the new value. What any mapping writes over a held parameter (a knob, a knob still gliding, aftertouch) is playing, so it never counts as such an edit and is never saved.
Rollback points, snapshots and the before-values of a slider gesture leave held keys out too. A value set before the press is not covered: the release still writes the mapping's rest over it.

## Consequences

A headless session can set a project up to be played and opens no input. A project that uses none of this saves as before. A project that already routed one of these signals with nothing behind it is
now reported. A channel removed from a running session stays on the signal list until the project is loaded again.
