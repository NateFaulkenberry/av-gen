# ADR-3190: Designer edits take the common settings and remove an output; the Details status chip turns

Status: accepted

## Context

A live art run refused `set_param randomseed` on a library node although the checker accepts Designer's common settings, could not
read a node with an output named `output` beside others without `node.output`, had no way to remove or replace an exposed output,
and called `designer.node_catalogue` fifty times (26 of them a single node in full). The Details panel's "Working" chip drew a
still glyph with the text close to the border.

## Decision

- `set_param`, `add_node` params and `bind_param` accept `randomseed`, `outputsize` (two integers, log2), `format`, `tiling`,
  `pixelratio` (integers) and `pixelsize` (two floats), and their `$` forms, on atomic and library nodes, written as Designer
  writes them.
- A source with several outputs resolves to the output named `output` when exactly one is; otherwise it is still refused.
- `remove_output {id}` removes the exposed output with its output node and root entry, under the same whole-graph checks.
- `designer.node_catalogue` takes `nodes`, up to 8 `{node, package}`, read in full in one call. The skill says to search once,
  read candidates together, not to repeat a lookup, and not to render maps an edit adds before the edit has succeeded.
- `kit::chip` has comfortable padding and an optional turning busy glyph; the Details chip uses it while Working, and the
  opening-project overlay uses the turning glyph too. `kit::chipDrawn` reports how a chip was drawn for the E2E suite.
- Amends ADR-3164: Send and Stop are always drawn, in fixed places, and are enabled or disabled instead of appearing and
  disappearing. Send is enabled when there is something to send; Stop is a pill with an X, enabled while any agent of the
  request works, and stops the whole request as before. Their width is always reserved in the message box's width.
