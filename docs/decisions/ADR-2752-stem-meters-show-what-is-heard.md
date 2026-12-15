# ADR-2752: The Stems tab meters show what is heard, and rest at zero

Status: accepted

## Context

The Level bar read `stem.<key>.level`, which is measured against the stem's own loudness (a quiet stem in a quiet
passage reads full), fell back to "the first signal" (an onset or a band) when absent, ignored the stem's gain and
mute, and kept moving while the transport was stopped.

## Decision

The bar shows the stem's absolute `rms` through its gain on a decibel scale (-60 dB empty, 0 dB full), only while the
transport is playing; it rises at once, falls with a 0.2 s time constant, and snaps to exactly zero when stopped,
paused or silent.
