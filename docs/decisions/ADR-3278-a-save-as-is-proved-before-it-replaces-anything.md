# ADR-3278: A Save As is proved before it replaces anything

Status: accepted. Extends ADR-2171 and ADR-2790.

## Context

`project.save_as` into another folder copied files, pointed the session at the copies, wrote the scene and wrote the project, in that order.
It knew models and the light rig; an entity's profile file kept its old name, so the new project's scene did not open. The call either said it
had worked, or failed after it had replaced files and moved the session: the title bar named a project that was not there, and a second try
over an existing project had already lost that project's files.

An ordinary save wrote a project that pointed at a scene file that was gone.

## Decision

- **Save As goes in five steps** (`Engine::saveProjectAs`): decide where every file goes; write them into a hidden folder beside the target;
  open the new scene from there; rename each file into place, the project file last; move the session over. Nothing anybody can see changes
  before the fourth step.
- **"It opens" means whole.** The reader leaves out a node it cannot make and only warns, so the proof also asks for every node of the scene.
  A refusal names the file that is missing, by its name and the folder it was in.
- **No file is lost on the way, whatever names it.** The reader only warns about a missing picture and says nothing of a missing night map. So
  every text of the scene that meant a file before the save has to mean one after it, or the save is refused by that name. This does not
  use the list below, so it also covers a kind of reference that somebody adds and forgets to list.
- **Each copied model brings every file it names**, also one that another model has brought already: a model looks from its own folder. A
  file it names in a folder next to its own keeps that place, below the folder the model is given. The reader opens a model without its
  pictures and only warns, so the proof asks for each of them, and a Save As that would leave one behind is refused.
- **An exported bundle is a Save As that nobody moves into** (`Engine::exportBundle`, `SaveAsOptions::keepSession`): the same copying,
  the same proof and the same swap, and then the session is put back. It had a copier of its own, which knew only the files lying directly
  beside a `.gltf`, put them all in one folder by name, and wrote a project with whatever it had. A file that is missing refuses a
  bundle, because whoever gets it has only what is in it; a picture a model was already without does not. The bundle's layout is
  now the one a Save As makes: the scene is `project.scene.json`, beside `project.json`, and no longer in `assets/`.
- **There is one rule for where a copied file goes** (`api::placeForCopy`): a free name, or the same bytes, with every file a model names
  fitting too. `scene.create_node` uses it for a model from outside the project. It put them all in `assets/models/` and kept a file that
  was there already under a picture's name, so the second model was drawn with the first one's picture.
- **What was missing already does not stop a Save As**, unless the scene cannot open whole without it. The result lists it, and Studio says it
  once. In that one case Save As is refused, and an ordinary Save still keeps the work: the scene goes on naming the file, and is whole again
  when the file is back. If that save also moves the scene, the session cannot read it again; it keeps what it has loaded and writes the new
  names (`scene::SceneFileNames`).
- **A replaced file is kept in the hidden folder until the project is complete.** An error puts files and session back. After a crash or a
  power cut the old files are still on the disk, in `.<project>.saving-XXXXXX/replaced/`.
- **There is one list of the files a scene can name** (`scene::forEachSceneFile`), with the rule each is found by: from the scene's folder,
  or from the folder of the file that names it.
- **Every place is checked where it really is.** Each file to be written passes the session's own check just before the first one is written.
  A link below the folders a session may write in is refused, by name; a link above them, such as a projects folder kept on another disk, is
  the person's own arrangement and works. A link that leads nowhere is left alone.
- **An ordinary save refuses to point a project at a scene file that is gone or cannot be read**, and says that Save As writes the scene that is
  open. Save As works from that state.
- **An ordinary save that has to write the scene into another folder than its own** goes the same way. The first scene file stays as it was,
  nothing is copied, and the new one names every file from where it now is.
- **The session keeps the path it was given.** Files are written to where a link of the person's leads, but the project stays in the folder
  they named, or Recent would list it under another.
- **An undo after the scene has moved** puts back a document that names its files from the old folder. The names are put right as it is read
  (`Engine::sceneFromHistory`), so undo and redo work on both sides of a save.
- **The open scene stays wherever its new names can be given to it as it is**: its models, the models of its procedurals and scatter layers,
  its light rig, and the profiles of its entities, which are taken in when the scene is read and not opened again. The test is that the scene
  then writes exactly the new file. So it keeps the positions stored for the scrubber, which a new reading loses: the first frame after a
  save at two minutes of Glowmere Valley 3 took 2.7 s, and takes 3 ms. Any other name, such as a material's picture, still has the
  scene read again. Stored positions are never carried into the new reading, because they hold on to parts of the scene they were taken in.
- **A save does not show in what is open.** When the scene has to be read again, the routes keep the state they run in and are bound to the
  new parameters, and the next frame puts the characters where a scrub to the playhead puts them. The same holds when a refused Save As puts
  the session back. `test_session_after_save.cpp` plays two sessions alike, saves in one, and compares every frame after it.

## Consequences

- A Save As reads the new scene once more, so it takes as long as opening the scene does.
- Two models that share a picture have one each in the copy, so the copy holds more texture data than the original. The same goes for
  a bundle, and for models brought in by `scene.create_node`. A copy of Glowmere Valley 3 holds 425 MB of textures, the original 205 MB.
- A picture under the project's `art/` goes to the same place in the new project. It used to be copied into `assets/textures/` as well. A
  project saved that way is read as before.
- There is no one place where a new kind of file reference must be declared: each reader names its own keys, and the published schema leaves
  whole blocks untyped. No test can therefore ask for a row in the table; the comparison above is what guards it.
- A scatter layer with no category is judged solid or not by words in its model's path (`classifyAsset`), the folder's name among them. A copy
  goes to another folder, so a model that only its folder named a rock or a tree is walked through in the copy. A category settles it.
- `project.save_as` that is refused leaves the folder, the project path, the unsaved mark and the undo history as they were.

## Rejected

- Writing over the files and putting them back after an error: a crash in between loses them.
