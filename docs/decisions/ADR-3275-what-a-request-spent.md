# ADR-3275: What a request spent, its agents included

Status: accepted. Amends ADR-2413 and ADR-2450 (the per-agent counts).

## Context

Details > Usage showed an agent that wrote 1,307 tokens as 309 and the orchestrator's 1,828 as 54. The request's own line left the
agents out, and nothing counted what was written to the prompt cache, most of what is new to the model. Claude Code's lines say:

- An `assistant` line carries the usage its message *began* with. Its input counts are final; its output is the first token or two.
- A `result`'s `usage` is exact, for one turn of the main thread.
- A `result`'s `modelUsage` is exact, everyone's, by model. It counts from the start of the conversation and goes on through a resume.
- Partial messages (`--include-partial-messages`) are sent for the main thread only.

## Decision

- **Input and cache** come from the messages, as before, and now with the cache writes.
- **The orchestrator's output** is the sum of its results. **The agents' output** on a model is what `modelUsage` says was written on it, less
  what was there when the request began and less the orchestrator's own.
- **Two agents on one model** can only be counted together. Each gets a share by its number of messages, marked `outShared`, and the row says
  "about". With the default models it does not happen.
- **A conversation from an earlier Studio run** has a total already. At the first result, a model given more than the request's messages
  account for had worked before; an agent's output from before that first result is then left out, not guessed.
- **A request ended before a result** (Stop, a lost child) keeps the low count for what no result had counted.
- **The request's total** is the sum of its agents'. In the UI "in" is what was new to the model, cache writes included; what was read from the
  cache is beside it. Requests already in a journal keep the numbers they were written with.
