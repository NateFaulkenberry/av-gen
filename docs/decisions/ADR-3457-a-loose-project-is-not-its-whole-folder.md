# ADR-3457: A loose project is not its whole folder, and the person's files are closed to Painter and Sampler

Status: accepted (2026-12-31). Amends ADR-3130, ADR-3131 and ADR-3449.

## Context

AV Gen takes the folder a project file lies in for the project's, and looks through it for finished renders, pictures, sounds
and missing files. With the file loose in the home folder that is everything the person has: opening such a project made macOS
ask for the Photos and Media library, for a list on the Inspect page. ADR-3449 closed such a folder to the assistants; the
person's own pages still walked it.

Painter and Sampler ran without the art programs' sandbox, in which neither starts (ADR-3130, ADR-3131); Sampler had its
network closed, and nothing else was. They were given the project's own files by name. An OBJ or FBX can name files anywhere, a
script that still runs can change a file after it was checked, and Painter makes its maps' file names from the model's material
names.

## Decision

A project in a folder that holds far more (`ai::tooWideForAgents`: the home folder, the ones macOS makes in it, a folder that
holds one of those, the top of a disk):

- is looked for beside its file, without going into other folders, and in the folders AV Gen makes in a project (`art`, `assets`,
  `audio`, `entities`, `looks`, `references`, `renders`, `reports`, `scenes`, `shaders`, `takes`), links left out
  (`api/project_places`). Finished renders, the Assets page, what may be imported, recipes and the search for a missing file
  all do so. The Assets page also shows the files the project uses that lie beside it;
- is not cleaned up. Clean-up removes files only in `art/`, `renders/`, `assets/` and its own kept pictures, and does so here
  too, but to know what is used it reads every document in the folder, here the person's. A smaller look would be unsafe: a
  document it did not read could name a file it removes. Settings says that the project needs a folder of its own;
- is, when another copy of AV Gen has it open, counted as using what it might use.

A project in a folder of its own is unchanged, wherever that folder is.

The person's files are closed to Painter and Sampler (`personalWallProfile`). It is a looser wall than Blender's: a normal
launch, but that every home folder and other disk is closed for reading, writing and links, and so are the home's Library
folders where other programs keep the person's things (other Application Support, mail, messages, browsers, cloud folders,
containers). The rest of Library (preferences, caches, the Keychain, which the licence needs), Adobe's folders, the shared
temporary folders and the network stay open, the network for Painter only. On 2026-12-31 the real Painter 12.2.1 and
Sampler 6.1.1 each finished a job under these rules with a private test file refused. Without `sandbox-exec` neither is
offered.

Painter and Sampler open only what Studio wrote for the job, in the job's own folder:

- the model is written anew from its points, faces and material names (`ai/painter_mesh`). Every other line is left out, and a
  material gets a plain name of its own. An FBX is converted by Blender in its sandbox, as a GLB was;
- the picture, and a material of the person's library, are copies;
- Painter saves in the job's folder, and Studio copies the project file and the maps into `art/`;
- a job whose program reports a file outside its folder is refused whole.

## Consequences

- A render in a folder the person made up, in a loose project, is not listed.
- Without Blender, Painter no longer takes an FBX.
- A material's name in the maps can differ from the model's, when that was not plain.
- A Painter plugin or shelf the person keeps in another folder of their home does not load in a run of Studio's.
- Still open to the two programs: the Keychain, the preferences and the shared temporary folders. No assistant's code runs in
  either; what a material made by someone else can do inside Painter now ends at the wall.
