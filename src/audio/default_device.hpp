#pragma once

// ADR-2885: following the system's default audio device on our own thread.
//
// miniaudio 0.11.25 tracks every Core Audio device opened with a NULL device id, and when the default output or input
// changes (an external monitor plugged in, headphones, a Multi-Output switched to) it reinitialises that device on Core
// Audio's own notification thread: it frees and rebuilds the device's data converter there, against our audio callback
// and against our own init and uninit. That aborted avgen twice at the same instant ("pointer being freed was not
// allocated", ma_default_device_changed__coreaudio -> ma_device__post_init_setup). The vendored header is not patched;
// tracking is skipped by opening the default device by its explicit id (resolved here), and a change of the default is
// noticed by a listener that only bumps a counter. The owner of the device (AudioPlayer, AudioInput) reads the counter
// on its own thread and reopens through its ordinary open path.

#include <cstdint>

namespace avgen::audio {

// A counter that rises each time the system's default output (or input) device changes. The first call registers the
// listener (Core Audio, macOS only: elsewhere it never rises). The listener sets an atomic and nothing else.
[[nodiscard]] std::uint64_t defaultDeviceGeneration(bool output);

// Tests: what the listener does on a notification.
void noteDefaultDeviceChangedForTest(bool output);

} // namespace avgen::audio
