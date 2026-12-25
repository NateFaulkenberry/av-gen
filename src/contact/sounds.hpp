#pragma once

// The sounds a contact can make (ADR-3241), made here from sines and noise: nothing is recorded or read from a file.
// Each is a pure function of its settings and a seed, so a contact sounds the same every time and no two quite alike.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace avgen::contact {

enum class Sound : std::uint8_t { Step, Thud, Rustle, Splash, Chime };
inline constexpr std::size_t kSoundCount = 5;
[[nodiscard]] const char* soundName(Sound sound);

struct SoundShape {
    Sound sound = Sound::Step;
    float hardness = 0.2f; // of what was touched: 0 moss, 1 stone
    float pitch = 1.0f;    // times as high
    float force = 1.0f;    // 0..1, how hard it was touched: a light touch is duller
    std::uint32_t seed = 0;
};
// The longest any of its kind lasts.
[[nodiscard]] double soundSeconds(Sound sound);
// Mono. How loud it is means nothing: whoever plays it sets the level (audio/under_track.hpp).
[[nodiscard]] std::vector<float> makeSound(const SoundShape& shape, std::uint32_t sampleRate);

} // namespace avgen::contact
