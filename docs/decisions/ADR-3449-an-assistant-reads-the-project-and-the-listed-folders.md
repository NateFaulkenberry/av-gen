# ADR-3449: An assistant reads the open project and the folders the person listed, and nothing else

Status: accepted (2026-12-31). Amends ADR-3192, ADR-3400, ADR-3425 and ADR-2419.

## Context

Settings > Readable folders says which folders an assistant may read. The engine tools had one more: Downloads, so that a
file there could be imported, with the Desktop as a half-way case. The owner found it by asking for a song in Downloads and
getting it, and asked that no exception of that kind exist. An audit of every route found six more:

- a project file lying loose in Downloads, on the Desktop or in the home folder opened that whole folder, to read and write;
- `document.patch` took any path in a scene, and the engine loads what a scene names;
- `scene.create_node` took a model of the project that names files elsewhere, and `world.generate` a recipe that does;
- Blender's and Houdini's scripts could read other disks, other accounts and the shared temporary folders, could give a file
  of the person's a second name inside the project by a hard link, and could leave a symbolic link there;
- a refusal named the place a link in the project leads to.

## Decision

- An assistant's session has no folder of its own. Its files are the open project's and those in the listed folders, asked
  for at every call. `settingsReadRoots` is gone: a listed Desktop is a listed folder like any other.
- The person's own session keeps Desktop and Downloads, and whatever they pick or drop, from anywhere.
- A project's folder is an assistant's only when it is the project's: not the home folder, one of the folders macOS makes in
  it, a folder that holds one of those, or the top of a disk (`ai::tooWideForAgents`). The message box says so in the line
  ADR-3425 has, with Save a Copy; a request is refused; and the path policy opens nothing of it. A project in a folder of
  its own inside Downloads is a project like any other.
- A name an assistant adds to a scene is judged like a file it asks for (`api/named_files`), and so is what that file names:
  a model's buffers and images, a nested scene, a graph, a material, a list. A name the scene had already is not judged; it
  loads and saves as before. A node's model and a world recipe's library get the same.
- A project file under `art/` is not opened or checked for an assistant: scripts write there.
- The art programs' sandbox closes `/Users`, `/Volumes`, `/private/tmp`, `/private/var/tmp` and `/private/var/folders` as it
  closed the home folder, sizes and dates included, but for the project, the lane's own folders and the program. It allows
  no hard link or clone of a file outside those, and no symbolic link in `art/`. A model a run wrote that names files outside
  the project is deleted when the run ends.
- The material library, which the art programs read in place, stands in the Readable folders list, marked as what it is. It is
  changed in its own field only.
- A refusal says what the person can do: move the file into the project or Documents/AV Gen, add its folder, import it
  themselves, or attach it. It does not say whether the file is there, nor where a link leads.

## Consequences

- An assistant asked for a song in Downloads says that it may not read it, and what to do.
- What a script can still learn: opening a file in a closed place answers "not allowed" when it is there and "no such file"
  when not. macOS answers that before the sandbox does, so a guessed full name can be confirmed. No content, size or date.
- A script that is still running can change a model between the check and the load. What it names is then drawn once; the
  file is deleted when the run ends.
- Not changed, because work depends on them, and for the owner to decide: files outside the project that a scene already uses,
  the art programs' own folders, AV Gen's skill texts, the assistants' own saved data, and
  Painter, which runs without the sandbox.
- A scene an assistant changes can no longer be pointed at a file outside the project, even in a listed folder: it is
  imported first, as everywhere else.
