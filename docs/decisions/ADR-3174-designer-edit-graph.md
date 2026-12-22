# ADR-3174: The art agent edits a Designer graph in checked steps, proved by a render

Status: accepted

## Context

See ADR-3173. With the graph readable, the agent still had to rewrite it whole to change one setting or add one node, with
nothing checking the result before a lenient compiler accepted it.

## Decision

- **`designer.edit_graph`** takes `sbs` (a graph under `art/src`) or `name` (a new empty graph, `art/src/designer/<name>.sbs`,
  refused when it exists) and `edits`, applied in order: `set_param`, `set_default`, `add_node` (an atomic node, or a library
  graph, which adds its dependency), `remove_node` (refused while another node reads it, and for a graph's input and output
  nodes), `connect`, `disconnect`, `expose_input` (a setting, or a colour or greyscale image input with its input node),
  `expose_output` (with a usage), `bind_param` (a node's setting follows an exposed setting). A node is its id or a name
  given with `as` earlier in the call.
- **Checked before anything is written.** Each edit is validated as it is applied (names, types and arity, existing nodes and
  outputs). The result is checked as a whole, and a problem the edit introduced refuses it (a problem the file already had
  does not). The text then passes the same file checks as `designer.cook`. A refusal names the edit and the reason and
  writes nothing. `check: true` stops there.
- **Kept with a backup.** The previous file stays beside the edited one as `<name>.sbs1` (as Blender keeps `.blend1`). The
  graph is compiled by `designer.cook`'s own path; when the compile fails the file is put back.
- **Proved by a render.** The compiled graph is rendered at 64 pixels; the result gives each output's mean colour and, when the
  graph compiled before the edit, the same for before and whether the pixels changed. A compile that succeeds is not taken
  for a picture that is right.
- A skill section says how to combine two materials at the map level: render each material's maps, blend them with a mask in
  a small graph of the agent's own, never nest a compiled library material as a node (the compiler copies it whole).

## Consequences

- One Designer run at a time, as before; the tool is refused during a show and cut off when one starts.
- The proof render uses the CPU engine at 64 pixels.
