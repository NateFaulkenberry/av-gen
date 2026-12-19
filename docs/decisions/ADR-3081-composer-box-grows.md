# ADR-3081: Create's message box takes any length of text and grows with it

Status: accepted

## Context

The owner could not paste a large spec into the chat. The draft was a fixed 4 KB buffer, so a longer paste was silently
cut, and the box was always three lines tall.

## Decision

The draft is a `std::string` that the field grows through ImGui's resize callback; there is no cap. The box is three
lines tall when short and grows with its wrapped text to 40% of the Create panel (`composerBoxHeight`), then scrolls
inside; the thread above shrinks to match. The wrapped height is measured again only when the text or the width
changes. The message goes to Claude Code on its stdin as a stream-json line, so its length is not limited by the
OS's argument size.

## Consequences

Studio E2E `regress.chat-large-paste` pastes 24,000 characters, checks the box and checks that Claude Code was handed
the same text.
