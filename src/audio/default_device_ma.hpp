#pragma once

// ADR-2885: the part of audio/default_device.hpp that needs miniaudio's types.

#include <miniaudio.h>

#include <optional>

namespace avgen::audio {

// The id of the current default playback (`output`) or capture device, from a throw-away context. nullopt when the
// backend names none (the caller then opens with a NULL id, as before, and keeps miniaudio's tracking).
[[nodiscard]] std::optional<ma_device_id> resolveDefaultDevice(bool output);

} // namespace avgen::audio
