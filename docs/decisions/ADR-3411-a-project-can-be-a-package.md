# ADR-3411: A project can be a package

Status: accepted

## Context

A project was a folder holding `Name.json`, its scene, its assets and its history. A person who wanted to open it had to find one file in that folder, and a project copied without its folder was broken. On
macOS a folder can be shown as one file: a package. A true archive (zip) was considered. Every save would then rewrite gigabytes of models and sound, and the renderer, the tools and an autosave all read and
write single files of an open project.

## Decision

`Name.avgen` is a project folder with that ending. What is inside is what a project folder always held, under the same names, so nothing that reads or writes a file of the project changes.

`app/project_package` answers three questions for everybody (Studio, the tools, the command line):

- **Which file is the project.** The one `.avgen/package.json` names (`{"format": "avgen-package", "version": 1, "project": "Name.json"}`); then `<package name>.json`; then the only project in it. More than
  one with nothing to choose by is refused, and the files are named. Every save into a package leaves the record when none names a file that is there.
- **What it is called.** The package's name. A person renames a package in Finder, and the files inside keep the names they were saved with: renaming them too would mean rewriting the scene, the history and
  whatever refers to them, at a moment AV Gen may not be running.
- **Which one item Finder shows for it**, for a list of recent projects, a location and "Show in Finder".

New Project, Save As and a first save make a package. So do `project.create` and `project.save_as` for a name or a path without an ending. They make a plain folder when it is asked for
(`Name/`, `Name/Name.json`) or is there already.

A path a person or a program hands over may be the package, a plain project folder, or the project's own file. Plain project folders keep working where they are.

## Consequences

- An `asset://project/` id, a relative path, `.avgen/` and every tool that works beside the project file are unchanged.
- `project.list` names a package without its ending, and a bare name finds a package or a plain folder. The plain folder wins when both exist.
- A record that is broken, or that names a file outside the package, is passed over rather than trusted.
