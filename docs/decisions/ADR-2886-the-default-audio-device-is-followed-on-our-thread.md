# ADR-2886: a change of the default audio device is followed on our own thread

Status: accepted (2026-12-17), eng/engine-followups-1217

Builds on ADR-1550 (a device someone else runs keeps its buffer).

## Context

avgen aborted when the macOS default output changed (an external monitor plugged in): two processes died at 17:35:47 with the
same stack on Core Audio's notification queue: `ma_default_device_changed__coreaudio` -> `ma_device__post_init_setup` -> `free`
-> "pointer being freed was not allocated". miniaudio 0.11.25 tracks every Core Audio device opened with a NULL device id; on
a change of the default it reinitialises the device on Core Audio's thread and frees and rebuilds the data converter there,
against our audio callback and against our own init and uninit (one process was loading stems on the main thread). The
latest miniaudio release (0.11.26) lists no fix for it, and the vendored header is not patched.

## Decision

1. `AudioPlayer` and `AudioInput` open the default device by its explicit id, resolved from a throw-away context
   (`resolveDefaultDevice`). With an id, miniaudio does not track the device, so nothing is reinitialised on Core Audio's thread.
2. `defaultDeviceGeneration(output)` is a counter that a Core Audio property listener on the system object raises; the
   listener does nothing else. It is registered by the first call, which both owners make before resolving the id, so a change
   in between counts.
3. `AudioPlayer::followDefaultOutput()` and `AudioInput::followDefaultInput()` run once a frame from `Engine::watchInputDevice`.
   When the counter moved they release the device and reopen through the ordinary open path (the ADR-1550 courteous buffer rule
   included), on the engine's thread. The player keeps the playhead and the playing state and re-marks the analysis stream; the
   input keeps its sources and gain (open rebuilds the taps). A failed reopen is retried once a second.

## Tests

`tests/unit/test_default_device.cpp`: the notification only raises its counter; with nothing open following does nothing;
and, with `AVGEN_AUDIO_DEVICE_TESTS=1` (ADR-1550), a default-output change while playing reopens the device, keeps the playhead
and goes on playing, once per change. Not tested by a real switch: see the report.
