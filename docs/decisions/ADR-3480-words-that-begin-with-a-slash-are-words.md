# ADR-3480: Words that begin with "/" are words

Status: accepted. Builds on ADR-3272 and ADR-3471.

## Context

Claude Code runs a message that begins with "/" as one of its own commands or the person's. AV Gen marks every line it writes
with `client_composed` (ADR-3272), and the mark turns that off. Checked with `tests/tools/claude_live_probe.py`'s sandbox, the real
2.1.357 against a local stand-in, no account: with the mark `/context`, followed by the project's state as AV Gen sends it, reached
the model as text, in a new and in a resumed conversation; without it the command ran. Nothing in Claude Code's documentation
promises the mark, AV Gen accepts versions from 2.1.318, and only 2.1.357 was tried here. Gemini is started with
`--disable-slash-commands`. Claude Code's flag of that name also switches off the skills the agents use.

## Decision

A second safeguard. The person's words whose first character that shows is "/" are sent behind "The person wrote this message:".
Spaces, line breaks and hidden or broken characters before the "/" are passed over when looking for it, because what Claude Code
passes over may change. All other typed words are sent byte for byte as before. Words of another program or of a phone always
have their own line, which says whose they are.

It is in `ai::sourcedText`, which `composeUserTurn` calls for every message to either assistant: a new request, one sent into a
running request, notes alone, the next message in a resumed conversation, and what goes again after a limit or a refused resume.
The chat, Undo's label and the journal keep the person's words without the line.

The mark is tested on each of those paths, so losing it fails a test.

## Consequences

A path ("/Users/...") gets the line too; the orchestrator reads it as what it is. A "/" further into a message gets none.
