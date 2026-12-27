#include "app/rehearsal_sound.hpp"

#include "audio/audio_file.hpp"
#include "take/take_audio.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <numbers>

namespace avgen::app {
namespace {

constexpr std::uint32_t kRate = 48000;

// Two bars at 120 BPM: a kick on each beat (quieter in the second bar), a bass note, hats between the beats, a soft
// chord, and a tone that sweeps upwards over the loop. The same samples every time.
std::shared_ptr<const RehearsalSound> synthetic() {
    auto out = std::make_shared<RehearsalSound>();
    out->kind = "synthetic";
    out->description = "a 4 s loop at 120 BPM: kick, bass, hats, a soft chord and a rising tone";
    const std::size_t frames = kRate * 4;
    out->samples.resize(frames * 2);
    std::uint32_t noise = 0x9e3779b9u;
    double sweepPhase = 0.0;
    const double tau = 2.0 * std::numbers::pi;
    for (std::size_t i = 0; i < frames; ++i) {
        const double t = static_cast<double>(i) / kRate;
        const double beat = std::fmod(t, 0.5);
        const double kick = (t < 2.0 ? 0.55 : 0.3) * std::exp(-beat * 22.0) * std::sin(tau * 55.0 * beat);
        const double bass = 0.14 * std::sin(tau * (t < 2.0 ? 55.0 : 73.4) * t);
        noise ^= noise << 13;
        noise ^= noise >> 17;
        noise ^= noise << 5;
        const double off = std::fmod(t + 0.25, 0.5);
        const double hat = 0.18 * std::exp(-off * 60.0) * (static_cast<double>(noise) / 2147483647.5 - 1.0);
        const double chord =
            0.03 * (std::sin(tau * 220.0 * t) + std::sin(tau * 277.2 * t) + std::sin(tau * 329.6 * t));
        sweepPhase += tau * (300.0 * std::pow(20.0, t / 4.0)) / kRate;
        const double sweep = 0.04 * std::sin(sweepPhase);
        const auto v = static_cast<float>(std::clamp(kick + bass + hat + chord + sweep, -1.0, 1.0));
        out->samples[i * 2] = v;
        out->samples[i * 2 + 1] = v;
    }
    return out;
}

} // namespace

Result<std::shared_ptr<const RehearsalSound>> rehearsalSound(const nlohmann::json& spec) {
    if (spec.is_null() || spec == nlohmann::json("synthetic")) {
        return synthetic();
    }
    if (!spec.is_object() || !spec.contains("file") || !spec.at("file").is_string()) {
        return fail("`sound` is \"synthetic\" or {{\"file\": \"a sound file of the project\"}}");
    }
    const std::filesystem::path path = spec.at("file").get<std::string>();
    if (take::isTakeAudio(path)) {
        return fail("a take's recording is not read: it may hold a voice");
    }
    auto file = audio::AudioFile::load(path);
    if (!file) {
        return fail("the sound file could not be read: {}", file.error().message);
    }
    const auto all = file->interleaved();
    if (std::none_of(all.begin(), all.end(), [](float v) { return std::abs(v) > 0.001f; })) {
        return fail("'{}' is silent: a rehearsal against silence would show nothing the sound does",
                    path.filename().string());
    }
    auto out = std::make_shared<RehearsalSound>();
    out->kind = "file";
    out->description = fmt::format("{} ({:.1f} s, looped)", path.filename().string(), file->durationSeconds());
    out->sampleRate = file->sampleRate();
    out->channels = file->channels();
    out->samples.assign(all.begin(), all.end());
    return std::shared_ptr<const RehearsalSound>(std::move(out));
}

} // namespace avgen::app
