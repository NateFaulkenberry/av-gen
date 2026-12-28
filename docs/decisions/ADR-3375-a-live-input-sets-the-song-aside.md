# ADR-3375: a live input sets the project's song aside

Status: Accepted

## Context

Opening a live input dropped the engine's decoded song but left it in the output player, so the transport played a
song that `hasAudio()` said was not there. The song stayed in the project's arrangement, was saved with it, and could
not be seen or removed in Studio. Agents were told the project had no audio.

## Decision

While a live input is open the song is **set aside**: its decoded buffer and analysis are held, the player has no
source, and `hasAudio()`, `audioFile()` and `track()` answer as for a project with no audio. The project still holds
it: the arrangement and the audio path are unchanged, so a save writes what it wrote before. Closing the input puts it
back without a second analysis. A song loaded or imported while an input is open goes straight aside. Opening an input
is no longer counted as replacing the arrangement, so a reference to a missing song is kept too.

State reads that agents use say so (`songNotInUse: {file, why}`), and Studio shows the song by name in the Stems tab
and in Assets, with a control that removes it as one undoable step.

**An offline render uses the project's song, even when a live input is set.** A render's engine has no live input, so
it loads the song and puts it in the video. A person who does not want that removes the song from the project.
