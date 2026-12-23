#include "music/loudness.hpp"

#include <ebur128.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>

namespace avgen::music {

namespace {

struct StateDeleter {
    void operator()(ebur128_state* s) const { ebur128_destroy(&s); }
};
using State = std::unique_ptr<ebur128_state, StateDeleter>;

constexpr double kShortTermNeedsSeconds = 3.0;

} // namespace

Result<LoudnessResult> measureLoudness(std::span<const float> interleaved, std::uint32_t channels,
                                       std::uint32_t sampleRate, const LoudnessProgress& progress) {
    if (channels < 1 || channels > 6) {
        return fail("loudness: {} channel(s); the standard weights mono to 5.1", channels);
    }
    if (sampleRate < 8000) {
        return fail("loudness: the sample rate {} Hz is too low to measure", sampleRate);
    }
    if (interleaved.empty() || interleaved.size() % channels != 0) {
        return fail("loudness: there are no whole frames of audio to measure");
    }
    const std::size_t frames = interleaved.size() / channels;

    State st(ebur128_init(channels, sampleRate,
                          EBUR128_MODE_I | EBUR128_MODE_S | EBUR128_MODE_LRA | EBUR128_MODE_TRUE_PEAK));
    if (!st) {
        return fail("loudness: the measurement could not be set up");
    }
    if (channels == 1) {
        ebur128_set_channel(st.get(), 0, EBUR128_DUAL_MONO);
    }

    // 100 ms blocks: the short-term window is read between them, which is finer than the standard's once-a-second.
    const std::size_t block = std::max<std::size_t>(sampleRate / 10, 1);
    double shortMax = -std::numeric_limits<double>::infinity();
    for (std::size_t at = 0; at < frames; at += block) {
        const std::size_t n = std::min(block, frames - at);
        if (ebur128_add_frames_float(st.get(), interleaved.data() + at * channels, n) != EBUR128_SUCCESS) {
            return fail("loudness: the measurement failed part way through");
        }
        if (static_cast<double>(at + n) / sampleRate >= kShortTermNeedsSeconds) {
            double s = 0.0;
            if (ebur128_loudness_shortterm(st.get(), &s) == EBUR128_SUCCESS && std::isfinite(s)) {
                shortMax = std::max(shortMax, s);
            }
        }
        if (progress && (at / block) % 100 == 0 && !progress(static_cast<double>(at + n) / static_cast<double>(frames))) {
            return fail("loudness: cancelled");
        }
    }

    LoudnessResult out;
    out.durationSeconds = static_cast<double>(frames) / sampleRate;
    out.provenance.kind = ValueKind::Measured;
    out.provenance.source = "libebur128 1.2.6 (ITU-R BS.1770-4, EBU R128)";
    out.provenance.basis = {"K-weighted, gated by the standard's rules, over the whole mix"};

    double v = 0.0;
    if (ebur128_loudness_global(st.get(), &v) == EBUR128_SUCCESS && std::isfinite(v)) {
        out.integratedLufs = v;
    } else {
        out.unavailable.push_back({"integratedLufs", "the audio has no 400 ms block louder than -70 LUFS"});
    }
    if (std::isfinite(shortMax)) {
        out.shortTermMaxLufs = shortMax;
    } else {
        out.unavailable.push_back({"shortTermMaxLufs", "the audio is shorter than 3 seconds, or silent"});
    }
    if (ebur128_loudness_range(st.get(), &v) == EBUR128_SUCCESS && out.integratedLufs.has_value() &&
        out.durationSeconds >= kShortTermNeedsSeconds) {
        out.rangeLu = v;
    } else {
        out.unavailable.push_back({"rangeLu", "the audio is too short or too quiet to have a loudness range"});
    }
    double peak = 0.0;
    for (std::uint32_t c = 0; c < channels; ++c) {
        double p = 0.0;
        if (ebur128_true_peak(st.get(), c, &p) == EBUR128_SUCCESS) {
            peak = std::max(peak, p);
        }
    }
    if (peak > 0.0) {
        out.truePeakDbtp = 20.0 * std::log10(peak);
    } else {
        out.unavailable.push_back({"truePeakDbtp", "the audio is silent"});
    }
    return out;
}

Result<LoudnessResult> measureLoudness(const audio::AudioFile& file, const LoudnessProgress& progress) {
    return measureLoudness(file.interleaved(), file.channels(), file.sampleRate(), progress);
}

} // namespace avgen::music
