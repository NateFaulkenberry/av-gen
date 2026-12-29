# ADR-3259: A plant leans from one place

Date: 2026-12-27. Mends a limit of ADR-3235 and ADR-3254.

## What was wrong

A plant's vertices each read the map of presses where they stood. Under the middle of a body the push turns about within a hand's breadth, so a
blade that lay across the middle had its two edges pulled opposite ways and was drawn out into a sheet. A keyed lantern standing in grass
showed it at once. ADR-3235 says that a copy in a field reads the map at its root. The shader never did.

## What is done

- A plant reads the map at its root when it is up to 0.5 m from its middle to its side, and leans as one. From 1 m it reads the map at each
  vertex as before, so a wide bush still parts where a body goes through. Between the two the place goes smoothly from the one to the other
  (`contact::plantParts`, and `pressReadAt` in `shaders/common.wgsl`).
- A copy's width is measured from its own origin over the whole of its source. A model's is its box, whose middle is the root.
- The answers the tools give about a plant already used its root.

## Known

- A clump over 1 m from its middle to its side that is modelled as one plant can still have a blade drawn out.
- A tuft whose root is within a few centimetres of a still body's middle is pushed hardly at all, and stands up through it.
- Narrow plants near a body lean by a slightly different amount than before.
