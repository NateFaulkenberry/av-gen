# ADR-3393: An agent puts words over the picture

Status: accepted

## Context

ADR-083 draws text and shape layers over the finished frame, and only the app's panel could make one. An artist's name on a live scene had to be made by hand. The layers were in no snapshot either, so an edit to one could not be undone.

## Decision

Four tools: `overlay.text`, `overlay.shape`, `overlay.list`, `overlay.remove`. The first two make a layer or change the fields given.

**The `composition` project block** is a snapshot block, as `shaders` is (ADR-3186): the layers a save writes, with every value their parameters hold. Putting one back is a sync by id, so a layer that stays keeps its parameters and what drives them.

**Whose layer it is.** A layer made by a tool says `madeBy: assistant` in the project. A name finds only those. A layer the person made is reached by its id, which only `overlay.list` gives; a new layer that would take a person's name is refused. A layer of the sequence is listed and never edited here: its overlay owns it. A duplicate made in the app is the person's.

**A font that is not installed is refused**, with the nearest names. A project from another machine still opens with the substitute, and `overlay.list` says so.

## Consequences

- The panel's name and words fields follow a change made elsewhere while they are not being typed in. They used to keep the old text of the selected layer, and one key press put it back.
- A background, post or late shader layer runs before the words are drawn and cannot act on them.
- Picture files are not layers yet. The compositor draws every layer from one glyph texture; a picture needs its own.
