# ADR-2684: the fake model reads a refusal

Status: accepted

## Context

The 13 Dec fix has to be proved end to end, through Studio's real control plane, relay and tools, with no Claude account. The fake `claude` (tests/tools/fake_claude.cpp) plays a fixed script. A fixed script cannot show that a refusal is enough to write the next patch: the test would only prove that its author knew the answer.

## Decision

A call in the fake's script may read an earlier call's envelope. Any string in its `arguments`, whether a key or a value, of the form `${<call id>:<json pointer>}` is replaced by the value at that pointer in the earlier call's structured result:

- a value that is the whole placeholder becomes that JSON value;
- a key takes its text.

An unresolved placeholder is left as written. The fake's log records each call's resolved arguments.

tests/integration/test_patch_guidance_agent.cpp plays the owner's request on the helix scene:

1. Each of the five wrong guesses is made once.
2. The next call is built only from the refusal: `didYouMean/0` as the key, `elsewhere/0` as the path, or `example/pointer` and `example/value`.
3. Every corrected patch succeeds.
4. The scene ends with a shadow-casting light, clouds and volumetric light, as one undo.

## Consequences

- Any future script can model a client that reads a result, with no logic in the fake beyond the substitution.
