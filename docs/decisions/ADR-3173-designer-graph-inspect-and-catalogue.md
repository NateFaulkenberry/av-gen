# ADR-3173: The art agent reads a Designer graph and searches the nodes it can use

Status: accepted

## Context

A Designer graph (`.sbs`) is plain XML, but the art agent could only write one whole through `designer.cook`, or read a
library page. To change a graph it had to rewrite the entire file. Designer's compiler is lenient: it exits 0 for a
connection to a node that does not exist and for a misspelled setting, so nothing told the agent what it had broken.

## Decision

- **`designer.inspect_graph`** reads an `.sbs` under `art/src` (or `designer:<package>`, one of Designer's own packages, read
  in place) with a strict XML reader (no DOCTYPE or entity declarations) and returns a compact map: exposed settings
  (type, default, range), image inputs, outputs with usage and what feeds them, every node (id, type, set values, `=name`
  for a value that follows an exposed setting, inputs as `{input: node[.output]}`, output ids), the package's dependencies,
  and `problems`. The answer is held to about 24 KB; a large graph continues from `nextNodeOffset`. It starts no process.
- **The checks** (`checkSbs`) are the ones the compiler does not make: a connection to a node or an output that is not
  there, an input the node does not have, a value where an image is wanted (and the reverse), a loop, two nodes with one
  id, a node type Designer does not have, a setting the node does not have, a value of another type or arity, a node
  reading an exposed setting that does not exist or has another type, an output with nothing feeding it (a warning).
- **`designer.node_catalogue`** searches, or returns in full, the atomic nodes (read from Designer's Python API reference:
  inputs, outputs, every setting with type, default and the choices of an enumeration) and the library graphs (read from
  Designer's packages: image inputs, outputs, settings with default and range). It is built when first needed from the
  installed Designer and kept in memory; nothing of Adobe's is copied into a project or the repository. Nodes that need a
  function graph or a resource (pixel and value processors, FX-maps, bitmaps, SVG) say so.
- Both are read-only and safe during a show.

## Consequences

- A file the agent edits is re-laid out when written (one node per line, one element per line above it), not byte for byte.
- Library graphs outside Designer's own packages (a project file used as a dependency) are not resolved: their nodes are not
  checked for inputs and settings.
