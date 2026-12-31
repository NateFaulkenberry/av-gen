# ADR-3424: Agreeing happens in the installer; the app only says what goes where

Status: accepted. Amends ADR-3400.

## Context

Create held the first message to Gemini until a person agreed to a notice, asked again for a project Claude had worked on, and
Settings had a tick box. The owner: agreeing happens at installation, unless Google or Anthropic require it in the app. Google's
terms, read on 2026-12-31, are accepted by using the service.

## Decision

- No agreement anywhere in the app: the notice step, the question for a project Claude worked on, the tick box, the control
  plane's two checks and the setting are gone. The setting is ignored in an old settings file.
- Settings > Gemini ends with "What goes to Google", words unchanged. Settings > Claude ends with "What goes to Anthropic" and
  "What Claude can see and do inside AV Gen". Both come after Readable folders, and are for reading.
- Nothing goes to Google unless Gemini is the assistant in use. An agy that never ran is started once to set itself up only when
  Gemini is in use and signed in, not when somebody who uses Claude opens the Gemini page.

The words about Anthropic were checked against code.claude.com/docs/en/data-usage on 2026-12-31. They are in
`src/ui/claude_notice.cpp`.
