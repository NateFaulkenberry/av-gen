# ADR-3419: a chosen MIDI device that is away does not silence the others

Status: Accepted

## Context

The saved MIDI input (`live.midiInput`) is a device name. With that device switched off, live input opened with a
filter that matched nothing, so a keyboard that was plugged in was ignored, and the input box read "All MIDI inputs".
With live input off, the "MIDI receiving" light stayed dark whatever was played, as if the keyboard were broken.

## Decision

- The choice is kept. While no connected source matches it, the hub listens to every input; when one does again, only
  to it. The panels say so in one line and the box shows "<name> (not connected)".
- A `--midi` filter is taken as it is: nothing matching means nothing is heard, as before. It holds for the whole run,
  whatever project is opened, until a person picks an input in the app. Like `--osc-port` and `--osc-bind`, it is kept
  beside the project's control map (`ControlHub::setRunAsk`), not in it, so it never reaches a project or marks one as
  changed.
- Going live listens to this Mac's choice (`ControlHub::setMachineMidi`) without writing it in the project (2027-01-02); only
  an input a person picks in the app is the project's.
- A name filter also connects a matching source that appears later (a device's second port, or one plugged back).
- Devices switched off in the MIDI panel stay off.
- A source that goes away, or is switched off, lets go of its own keys and pedal in the live note model and in the
  mappings. Changing what is listened to reopens the input, which lets go of everything held.
- The receiving light and the last note (Show setup, Perform) follow what the hub hears from the chosen device, with
  live input on or off. With it off, a line says that the scene does not react to what is played.
