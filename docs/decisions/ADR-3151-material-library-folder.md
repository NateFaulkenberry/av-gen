# ADR-3151: The person's material library: a folder of Substance materials the art agent searches first

Status: accepted

## Context

The art agent found no moss or forest-floor material in Designer's bundled library and stitched the ground together in
Blender. Substance 3D Assets (downloaded while signed in) has what the bundled set lacks, but only the person can sign in
and download. They chose a folder they fill themselves.

## Decision

- **A setting.** Settings > Claude > Agents > Material library: an absolute folder path (typed, or chosen with the folder
  picker), saved as `claude.agents.materialLibrary`. A relative path is dropped on read and refused on entry. A folder that is
  not there shows "Folder not found"; the lanes then list nothing from it and fail nothing. The count shown is the `.sbsar` and
  `.spsm` files under it, re-read every two seconds.
- **Listing.** `designer.list_materials` and `painter.list_materials` also walk the folder, recursively, skipping hidden
  folders and files and never following a link. Designer lists `.sbsar`; Painter lists `.sbsar` (kind material) and `.spsm`
  (kind smart). Each entry carries `source` (`library`, `project`, `painter` or `bundled`) and `group` (its folder's name);
  the words searched are its name and folders. The library comes first, so a limit never hides it, and a name that is in both
  the library and Painter's own set is the library's. Designer's `category` takes `library`.
- **Taking one.** `designer.info`, `designer.render` and the rest take `library:<group>/<name>`, `<group>/<name>` or a bare
  name; a name is matched only against the library's own listing, so no path can leave the folder, and a name shared by two
  groups is refused with the group form to use. `painter.texture` takes the same by `material` or `smartMaterial`. The file is
  read where it is, never copied into the project (a recipe records the reference, not the file).
- **Sandbox.** The Designer profile gains one read rule for the library folder (resolved), nothing else, and no write rule: a
  run cannot write into it, replace a material in it, or read a folder beside it (negative tests with the stand-in tool's
  `ops`). A folder whose path the profile language cannot quote is ignored. Painter runs unsandboxed and only opens the file.
- **Order.** The art agent's role and the art-apps, designer-authoring and painter-authoring skills say: the person's
  library first, then a graph written and cooked, and only last stitching in Blender. The designer-authoring skill gains
  moss and forest-floor guidance (noise layers, cell and stone scatter, height from the same graph).
- **No Adobe file is ever committed or put in test data**: tests make dummy `.sbsar` files in temporary folders.

## Consequences

- The person's library can be on any disk; it is never uploaded or copied.
- A real library `.sbsar` is only exercised by the person's own run; tests use the stand-in tool.
