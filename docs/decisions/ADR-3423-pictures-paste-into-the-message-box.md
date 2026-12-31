# ADR-3423: Pictures paste into the message box

Status: accepted.

## Context

Cmd+V pasted words only. A screenshot or a picture copied from a browser had to be saved to a file and attached.

## Decision

With the message box focused, Cmd+V with a picture on the clipboard attaches it; so does Edit > Paste in Create. The clipboard is
behind `platform::Pasteboard`, so tests use a stand-in. What macOS 26 puts there was read in a virtual Mac, and the rule is:

- copied files: the picture files among them are attached; other files are left to the ordinary paste (Finder adds each file's
  name as words and its icon as a picture, and neither is what was meant);
- a picture with no words, or with only an address or the address's name: the picture;
- otherwise the words.

A pasted picture is written to `references/Pasted picture N.png` (JPEG and GIF keep their kind; TIFF, HEIC and WebP become PNG)
and is then an attachment like any other. It is never written over a file or through a link. More than 100 MB or 8192 x 8192
pixels is refused with a sentence, and the words stay.

Chrome was not tried.
