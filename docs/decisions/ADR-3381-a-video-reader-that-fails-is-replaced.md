# ADR-3381: A video reader that fails part way is replaced, and reading goes on

## Context

On hosted CI runners, `footage.split` and `footage.compare` failed twice on videos the program had just written and
read: `'take.mp4' is damaged at about 4.5 s: Cannot Decode`. The file was sound. `AVAssetReader` decodes in a system
process, and a reader that loses it fails and cannot be restarted. Why it was lost on those runners is not known (they
are virtual machines running three test processes at once); the message kept no error number. A slow consumer alone
does not reproduce it on a developer's Mac.

## Decision

When a reader fails, a new one reads on from the first picture not yet handed over. After three failures in a row that
give no further picture the job fails, saying where the video "cannot be decoded", with AVFoundation's and
VideoToolbox's domains and codes. Each replacement is logged.

## Consequences

The caller sees every picture once. A file that really is damaged fails as before, a moment later, and is no longer
called damaged on the decoder's word alone. The next failure on a runner says which error it was.
