# ADR-3296: A person's own video becomes clips on this Mac

Status: accepted. Builds on ADR-3288 (the reader is a separate, optional install).

## Context

A person films themselves acting, attaches the video and says what it contains. An agent has to find those actions, have the body's motion read from them and put it on a
character. The video comes straight from a phone: turned, in ten-bit HEVC, at a rate that varies, sometimes long. It is private, and it is not trusted.

## Decision

- **Decoding and finding the person use macOS** (AVFoundation, Vision), in the app's process, on a job's thread. Size, length and rate are checked before a picture is decoded.
  Pictures go by their time, never by their number. Vision is kept off the graphics card.
- **`footage.split` finds movement, not meaning.** It measures how the drawn joints move ten times a second and cuts at quiet moments and at the cuts of an edited film. It
  says which parts move alike, why a part cannot be used, where both feet leave the floor and where a hand seems to rest on the floor or the body: the reading gets those wrong. The agent matches the parts to the person's words by looking at sheets of stills.
- **`footage.read` runs the reader shut in**: the art sandbox with no network, nothing of the home folder and no graphics card; low priority, four threads, one read at a time on the
  Mac. Its temporary pictures go however it ends, also when the app is killed: the script watches a pipe that closes with the app, and the next read clears what a dead process left.
  It stands still while a live show runs. Every file of the installation is checked against its hash before the first read.
- **The agent says what it will read and how long it takes before it starts.** The time is measured on this Mac and remembered.
- **Only a person sets the reader up**, in Settings > Filmed takes: a folder that holds one, or an install after agreeing to the licences shown there. No tool can. The installer is the
  one of ADR-3288, carried in the app as text; what it fetches is not.
- The motion is written to `art/footage/<name>/motion.bvh` and enters through `motion.add` like any other.

## Consequences

macOS only. A container AVFoundation cannot open (Ogg, WebM) is refused in words. One person, whole body, still camera; the split says so when it is not. No fingers and no face.
A camera that moves quickly can be taken for a cut. Tests draw their own person and put a small script in the reader's place, so no film of anybody and nothing of GEM-X is needed.
