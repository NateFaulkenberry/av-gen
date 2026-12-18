# ADR-2983: An example that cannot open says it is not installed

Status: accepted

## Context

An example whose files are missing showed "Generate it with: <command>" in its tooltip and, on the Home card, "Its files have not been generated yet: run <command>". A person using AV Gen has no checkout to run the command in.

## Decision

Where an example cannot open, the tooltip adds "Not installed: this example's files aren't in this copy of AV Gen." and the Home card says the same as its reason; its menu label and card status read "(not installed)" and "Not installed" in place of "needs generating" and "missing files". The command stays where it belongs: the `generate` field of `examples/index.json` (`ExampleInfo::generate`) and the docs. An example that opens without its audio is unchanged.
