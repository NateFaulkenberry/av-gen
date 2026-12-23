# ADR-3189: New Project takes several audio files, one of them the track

Status: accepted

## Context

The New Project sheet took one audio file, so a song delivered as stems had to be created with one file and have the
others added by hand afterwards.

## Decision

- The sheet's audio picker is a multi-select. The chosen files are a list with Remove and Add; one file behaves as it
  did before (it is the project's track).
- With several files, one is the main track (`asset.import_audio`) and the rest are analysis stems
  (`audio.import_stem`), each with the key `stemKeyFor` gives and the default role, exactly the calls Import stem and
  the Create workspace make. A project made this way matches one where the stems were added afterwards.
- The main track defaults to the first file named like a full mix (mix, master, full, song), else the first file. The
  person can pick another; once they have, the default no longer moves it.
- A stem that fails to import is a notice; the project and the other files still go in.

## Tests

Flow tests drive the calls and keys (including duplicate names and a failing stem); a Studio E2E picks four files,
changes the main track, removes one, creates the project and checks the saved stems.
