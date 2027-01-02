# ADR-3500: a project that came from someone else is held to what it came with

Status: accepted

## Context

A project is JSON that names files, shader files and a place to send values to. Opening one did all of it: it read any file the
person's account can read, compiled and drew its shaders unchecked (the check of ADR-3187 ran only on layers an assistant
wrote), and opened the sender it named. That is right for a person's own project and wrong for one they were given.

## Decision

**It is told by evidence, never by suspicion.** Two things count (`app/project_arrival.hpp`):

1. `arrived` in the document: Export for sharing writes it into its copy, and a held project keeps it through every save.
2. macOS's download mark on the project file or its package, when it was made after this Mac first started a version that
   looks for it. That moment is written once. So every project that was here before opens as it did.

With neither, the project is the person's own and nothing changes: no fence is up, and asking costs one atomic load.

**Files.** `core/file_fence.hpp`. On open, every text of every JSON document that came with the project is looked at, whatever
its key, and the files they name outside are refused, with what links in the folder point at. Every reader of a file a project
can name asks first, on any thread and however late. A model that came with the project may name only files that did. A refused
file is a missing file to everything else (ADR-2164), so the reference is kept as it was written.

Outside is outside the project's folder, or outside the topmost folder macOS marked with it. The list is made from the
documents rather than being "everything else", so that the program's own files and what the person adds are never in it.

**Shaders.** One that fails the check is not installed and is kept as written. One that passes is installed but not drawn
until a short timed run (ADR-3187's) found nothing. A GPU that has just woken makes any layer look slow, so one over
the limit is timed again, for half a second at most, before it is refused.
A window tries one a frame, so it answers in between and the effects appear one after another; the footer says how many are left.
The limit is 100 ms a frame at 1920 x 1080, not the 25 ms of ADR-3187: that one is a rule of quality for what an assistant
writes. Here the question is whether the effect could freeze this Mac. A Mac with a quarter of the author's graphics speed
measures 9.5 ms as 38, and would lose harmless effects. What the code may do, and the 3 seconds for one frame, are the same.
In a show that run waits for the show to end.

**Sending.** Off until the person turns it on. Until then the place is not opened, nor its name looked up.

**Also:** a scene's `base` folder and a render's place outside the project are dropped.

**What the person allows or adds is remembered on this Mac** (`from-elsewhere.json` in the preferences folder), for that
project in that folder: files by name, shaders by content, sending by place. Never in the project, which could claim it.

**On the page.** One line under the top bar counts the kinds that are off, with Review and Dismiss; Overview's Needs
attention has one row for each kind, with Allow. In a show there is no line and Allow is gray. Allow is a button only: no
tool has it, so the assistant cannot allow. It runs at the start of the next frame, because it reads the project again.
Sending that is held stays on in the saved project, so that the next open asks again.

**Copies.** A take, a render and a preview open a copy this program wrote. It carries the opening's random session, known only
to this Mac, and gets the same fence. A copy with any other session is a project from elsewhere.

## Consequences

- Not caught: a project that came by USB stick, a shared folder, `git` or `curl`, and was not made by Export for sharing.
  macOS does not mark those. They open as the person's own.
- A person who opens their own export, or downloads their own project, is asked like anybody else.
- Somebody can take `arrived` out of a document by hand. It is a label for honest copies; the download mark is the other half.
- A single file opened from Downloads can use what else is in Downloads, its folder.
- The creative direction a project carries is read by the assistant. That is text, and is not handled here.
- A reader of a new kind of project file must ask `fence::admit`.

## The download mark, as checked on 2027-01-01 (macOS 27)

- Apple documents when the mark is made and its date (`LSQuarantine.h`), not the text of `com.apple.quarantine`.
- Written through Apple's own call on a made-up file, each kind (web, other download, mail, message, other attachment)
  gives flags `0081`, and the second field is the time in hexadecimal seconds since 1970. Downloads by two browsers on
  this Mac have `0181`, `01c1` and `03c1`. All have bit 0x1.
- A sandboxed app marks a document that it only opens or saves. That is reported as `0082`, without bit 0x1, which is why
  the bit is asked for: such a file is still the person's own.
- The mark is read as text because Apple's call gives nothing once bit 0x40 (checked and allowed) is set.
- Not tried: a real project received by Safari, Mail, Messages or AirDrop.

## Rejected

- Holding every project to its folder: breaks projects that link files elsewhere on purpose.
- Asking on every open: a question that always comes is answered without reading it.
- Refusing everything outside instead of a list: the program's own files and the person's additions are outside too.
- Rewriting refused paths in the document: the next save would lose what was written.

## Revisit when

- The Marketplace installs products: each is then held by its own record, not by a mark.
- macOS changes the mark's form: `readMark` then reads nothing, and only `arrived` holds.
