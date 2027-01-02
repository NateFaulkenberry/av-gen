# ADR-3524: a damaged file does not decide how much memory is asked for

Status: accepted

## Context

A 97-byte WAV file whose header promised more samples than a vector can hold ended the program: the loader reserved what the
header said, the reservation threw, and nothing caught it. That was so when the song was imported, when it was measured as a stem, and when a
project that names it was opened.

## Decision

- `AudioFile::decode` limits the declared length to what a file of that size can hold (16 samples a byte). It is only used to
  reserve; a file that holds more is still read whole. Songs, stems, takes, arrangements and rehearsals all read through it.
- A failed allocation while a sound file is read is an ordinary error that names the file.
- BVH: a channel or frame count that is not a number, is negative, or is more than the text has characters is an ordinary error.
  Converting such a float to an integer was undefined behavior.
- glTF: an accessor that holds fewer bytes than its count needs is made empty before anything reads it, with a warning that names
  it. The reader took the count on trust and read past the end of the buffer. An accessor with no bytes at all (allowed: zeros)
  may be as long as the longest one that has some. Everything that reads an accessor already left out an empty one.
- glTF: a mesh with no index list gets one made by the loader, from the vertices that are there. The parser made it before this
  check, for whatever number of vertices the file stated (`GenerateMeshIndices`, no longer asked for). A file that has such a mesh
  without positions was refused whole; now only that mesh is left out, as with an index list.

Looked at and left as they were, because their lengths already come from the file's size or are limited: take audio (`WavReader`),
embedded tempo, the glTF inspector and the analysis cache. A clip's sound (video) is read by AVFoundation in blocks; the place of a
block is the file's word, and no case was found.
