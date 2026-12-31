# ADR-3395: A shader layer reads the sound itself

## Context

A layer had the spectrum and a few levels, so it could not draw an oscilloscope, a stereo figure or anything else that
needs the samples.

## Decision

- Every layer has `audioWaveform`, 2048 x 1, RGBA16F: left, right, their mean, 1. It is the last binding, so no other moves.
- The window is oldest first. It starts on the rising zero crossing found in the 1024 samples of slack before it, so
  its end is at most 1024 samples (21 ms at 48 kHz) older than the instant. A steady picture was chosen over the last
  20 ms.
- `WaveformReader` keeps no state between frames. A song's window is a function of the song position: play, scrub and render agree.
  Above 48 kHz, samples are averaged in groups, so the window lasts about as long at any rate.
- A live input keeps its last 1.4 s in stereo beside the mono stream of the analysis, which is unchanged. The audio
  callback writes a ring under a sequence lock: no lock, no allocation. A take is delivered through the same path.
- A device that has sent nothing for 250 ms is silence.
- `audio.stereo` is the width from 0 to 1, for a file from the analysis (`width / (1 + width)`), for a live input from the
  window. `audio.width` keeps its meaning. While a file plays live both now come from its analysed track: the live
  analyser hears one channel, so `audio.width` was 0 in Studio and not in a render.
- A surface shader does not have it, as it has no other texture.

## Consequences

Each frame costs one read of about 3000 samples, and one 16 KB upload when the project has a layer. A file whose channels
are exactly opposite has no mean for the analysis to compare the sides with, and reads as width 0.
