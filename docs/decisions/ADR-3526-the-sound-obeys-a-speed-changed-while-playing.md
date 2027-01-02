# ADR-3526: the sound obeys a speed changed while the song plays

Status: accepted

## Context

ADR-102: the song is heard at speed 1 only, and at any other speed the picture goes by the clock in silence. A speed changed while
the song played did nothing until the next pause: the transport changed its number, nobody told the player, and the picture went on
following the sound at speed 1. Changed back from 2 to 1, there was no sound until the next pause.

## Decision

The engine remembers the speed it last put the sound in step at. On a frame that finds another speed while playing, it puts the
sound in step again, before it decides what the picture follows: away from 1 the player is paused, back at 1 it is moved to the
transport's position and started. It is the engine's tick that looks, not each of the three places that set the speed.

## How it was checked

`tests/unit/test_song_loops.cpp`: both directions while playing with no loop, with a looped part and with the whole song looped, and
from 1 to 2400 samples before the song's end, looping and not.
