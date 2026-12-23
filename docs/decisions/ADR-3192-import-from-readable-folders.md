# ADR-3192: The assistant's asset tools reach the readable folders, to look at a file or copy it in

Status: accepted. Amends ADR-3085 (its folders were for Claude Code's own file tools only) and ADR-3087 (the art agent
now reaches them, through the engine's asset tools only).

## Context

The person asked the assistant for a model from another of their projects. Claude Code's Read could see it (ADR-3085),
but the engine's tools judged paths with a list of their own (the Desktop, Downloads and the open project), so
`asset.inspect` answered `PERMISSION_DENIED` and nothing could copy the file in. The work stopped until the person copied
it by hand.

## Decision

- **One source.** `ControlPlane::readAccessNow` works out the readable folders and the closed places, the app's own
  content included, for both sides: each Claude launch's allow and deny rules, and every path an engine tool of the
  assistant's session reads. `PathPolicy` asks for it at each call, so a changed setting holds from the next one.
- **Two questions.** `PathPolicy::forRead` is unchanged in reach. `forImport` also admits a file in a readable folder. A
  tool uses `forImport` only when it looks at one file or copies it into the project:

  | Tool | Reaches the readable folders |
  |---|---|
  | `asset.get`, `asset.inspect`, `asset.preview` | yes |
  | `asset.import`, `asset.import_audio`, `audio.import_stem` | yes: they copy |
  | `asset.list_importable` | only the folder named in `folder`; without one it says which there are |
  | `asset.list`, `asset.search`, `world.list_recipes`, `world.generate` | no: they walk every root |
  | `project.open` | no: an open project's folder is writable, so it would turn a read into a write |
  | `project.validate`, `project.validate_start` | no: they load whatever the project names |
  | `scene.create_node` (asset, points), `material.set_textures`, `reference.board`, `document.patch` | no: import first |
  | `project.save_as`, `project.localize_assets`, `render.list_outputs` | no |

  A refusal from one of the others, for a path in a readable folder, says to import the file and use the id.
- **Nothing outside is named by a document.** `forImport`'s answer is never stored; an import returns the copy's id.
- **Closed places** are refused in read roots and readable folders, by name and by identity (device and inode, so another
  spelling on a disk that ignores letter case does not get past). A project kept inside a closed place is still the open
  project; a project folder that holds one does not open it.
- **Links.** A link is judged by where it leads (ADR-2208). The assistant's refusal says that it is a link and does not
  name the target. Outside the project a file with more than one hard link is
  refused: its other name may be anywhere, and nothing about the file says where.
- **Models name other files.** `api::gltfSidecars` reads a `.gltf` or a GLB's document and judges every buffer and image
  before the loader opens any of them. An absolute path, another scheme, and (to copy) a path above the model's folder are
  refused. A document that writes `uri`, `images` or `buffers` twice in one object is refused, because this reader keeps
  the last and the loader the first. A GLB with files outside itself is imported with them, laid out as a `.gltf` is.
  Placing a model by a path outside the project uses the same check, instead of copying the images that lay beside it.
- **The Desktop follows the setting.** It was a fixed root of the assistant's session. It is now a
  `settingsReadRoots` entry: a full read root while the setting covers it, closed otherwise. Downloads stays a fixed root.
- **`session.info`** reports `permissions.readRoots` as in force and adds `permissions.readableFolders`.
- **Other sessions** (the person's own, `avgen serve`, `avgen call`, MCP) have no such source and keep their roots.

## Rejected

- **Adding the folders to the session's read roots.** Every read tool would widen at once: `project.open` could make
  another project writable, and `asset.list` would walk every project the person has.
- **A copy tool of its own.** `asset.import` already copies, checks the load, keeps the manifest and can be undone.

## Consequences

- A copied model takes disk space again in each project that uses it. That is the price of a self-contained project.
- A shared texture folder beside the model (`../textures/x.png`) cannot be copied as it stands; the refusal says to export
  with embedded or adjacent files.
- Studio itself now opens files on the Desktop and in Documents for the assistant, so macOS may ask about those folders
  for Studio as well (ADR-3089).
- The file is judged and then opened. A person's own program that swaps it in between is not defended against; the agents
  cannot write in those folders.

## Revisit when

A tool needs a readable folder and neither copies nor only looks, or Downloads should follow the setting too.
