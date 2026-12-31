# ADR-3445: Level meters rise quickly and fall slowly

Status: accepted.

## Context

The audio meters jumped with every block, and the dBFS number moved with the end of its bar.

## Decision

1. One ballistics rule (`ui/kit/meter_logic.hpp`): a quick rise (about 50 ms), a fall of 22 dB a second, worked out from
   elapsed time. A peak goes up at once, holds 0.8 s and then falls.
2. The number sits to the right of its bar, right-aligned in a fixed width, and changes at most five times a second.
3. Used by every sound level meter: the main input and its channels in Show setup, Perform's recording level and audio
   line, the Edit audio tab's bands, level, peak and stems, and the Sonic panel's bars.
4. Drawing only. Measured values, signals and what agents read are unchanged. Stopped or closed, a meter empties.
   Progress bars, event pulses and beat and MIDI lights are as they were.
