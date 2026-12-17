# ADR-2891: Fable is a model choice for the orchestrator, the engine agent and the art agent

Status: accepted

## Context

Settings > Claude > Agents listed Opus, Sonnet and Haiku (`kAgentModels`, written before Fable). Claude Code accepts the alias `fable` for `--model`.

## Decision

`kAgentModels` is fable, opus, sonnet, haiku; the combo capitalises a listed alias, so the row reads "Fable". The value is stored as `fable` in settings.json and passed through unchanged (`claude --model fable`, the agents file's `model`). Nothing else enumerated the models. `regress.settings-fable-model` chooses Fable on all three rows with the pointer and checks settings.json and the agents file the fake Claude receives (an `--ai-script` run keeps its stand-in's setup, so the orchestrator's own `--model` is read from the saved settings, not argv).
