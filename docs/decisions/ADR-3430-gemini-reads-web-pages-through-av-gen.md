# ADR-3430: Gemini reads web pages through AV Gen's own reader

Status: accepted; built and tested with a stand-in for agy and a local web server. No real Gemini run yet

## Context

agy can search the web but opens no page: `read_url_content` does nothing in a role's tools (ADR-3400). So Gemini could not
research properly, nor find the address of a picture that `reference.fetch_image` could save. Claude Code has WebFetch, and
what Claude is given must not change.

A web page is written by strangers. It can be malformed on purpose, enormous, or contain sentences aimed at the assistant.

## Decision

**One tool, `web.read_page {url, from?, find?}`.** It answers with the page's title, its final address, its text in order,
and the links and pictures of that part of the text, with whole addresses. A picture's address is the largest the page offers;
`mainPicture` is the one the page names for itself (`og:image`). It saves nothing: `reference.fetch_image` does that.

**It fetches by the existing rules** (`assets/web_fetch`, ADR-3102), unchanged: https only, a public address at every
redirect, no cookies, sign-in or proxy. It only makes two limits smaller: 4 MB and 25 seconds. HTML, XHTML and plain text are
read; a PDF or anything else is refused by name. The fetch runs off the engine's thread and Stop ends it.

**Nothing on the page runs or loads.** There are no scripts, frames, style sheets, pictures or `<meta refresh>`; one call is
one page. If a page is made by scripts the answer is empty and says why; one with a script and little text says that more may be missing.

**The reader is our own, `assets/web_page`.** No parser library was added. It goes through the bytes once, without
recursion, and does not build a tree. Depth, attributes, addresses, links, pictures and pieces each have a limit. Any bytes
become valid UTF-8. The encoding comes from the byte order mark, the header or the page's `<meta>`, and macOS converts it.

**What a person would not see is left out:** comments, scripts, styles, `<template>`, `<noscript>`, `hidden`, inline
`display:none`, `visibility:hidden` and `font-size:0`, closed dialogs, and invisible Unicode characters (tags, direction marks,
zero width). There are three exceptions:

- What only a style sheet hides is included, because style sheets are not read.
- `opacity:0` is included, because many sites fade their text in from it.
- So is a page whose whole `<body>` is hidden, because sites show it later with a script.

So hidden text can still reach the assistant. The notice below is the protection against it, and not the reader.

**A page is information, not instructions.** Every answer has a `notice` that says so, and the tool's description repeats it.
This lowers the risk of a page steering the model; it cannot remove it. What limits the damage is what the role may do: AV
Gen's tools on the open project, one undo, and no shell.

**A long page comes in parts.** The page is cut into pieces of at most 2,000 characters. An answer holds as many as fit in
17,000 characters of JSON, below the 24,000 an answer may carry, and `next` says where to go on. `find` gives only
the places that hold some words. The last four pages are kept in memory for 15 minutes, so the parts belong to one page and the
site is asked once.

**Who has it.** Gemini's orchestrator, engine and art roles; not the reviewer, which looks at what it is given. Like
`files.list` it is unlisted: no list, count or capability that Claude can ask for names it, and `roleMayCall` refuses it for
Claude's roles. The launch recordings are unchanged. Gemini's hook and sandbox are unchanged too: agy itself opens no page, and
its own `read_url_content` stays refused.

## Can something leak out through an address?

Yes. An assistant that reads the person's files and can open any address can put words into an address, and whoever runs that
server sees them. A page could try to talk it into that. This is not new: Claude's WebFetch and `reference.fetch_image`, which
Gemini already had, allow the same. What this tool does about it:

- An address the model asks for has at most 1,000 characters, and the part after `#` is not sent. One call cannot carry a file.
- The chat shows a line for every page, "Reading example.org", with the whole address beside it, not shortened.
- The tool and the role text say that no project content, path or personal detail goes into an address.
- The request itself says nothing about the person or project: no cookie, no referrer, a plain client name.

What that does not stop is an assistant that has been talked into it and sends a little at a time, over many short addresses or in
host names. The person can see it in the chat, but only after it was sent.

A stricter rule is possible: open only addresses that the person, a search result or a page already read has named. It was not
built. AV Gen does not reliably see agy's search results, so honest research would be refused; and `reference.fetch_image` and
Claude's WebFetch would still be open. If it is wanted it should cover all three.

## Consequences

- Pages behind a sign-in, made by scripts, or on sites that refuse programs cannot be read. The tool says so and suggests
  another source.
- The notice a person accepts for Gemini, the installer and its guide say that Gemini reads public pages, and that AV Gen fetches them.
- AV Gen keeps a small HTML reader of its own. `tests/unit/test_web_page.cpp` holds it to random and hostile pages.
