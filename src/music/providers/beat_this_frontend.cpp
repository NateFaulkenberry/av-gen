#include "music/providers/beat_this_frontend.hpp"

#include "analysis/fft.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <numeric>

namespace avgen::music::providers::beat_this {

namespace {

constexpr double kFMin = 30.0;
constexpr double kFMax = 11000.0;
constexpr std::size_t kBins = kFft / 2 + 1;

// Slaney's mel scale: linear below 1 kHz, logarithmic above (torchaudio's `_hz_to_mel` and `_mel_to_hz`).
double hzToMel(double hz) {
    constexpr double fSp = 200.0 / 3.0;
    constexpr double minLogHz = 1000.0;
    constexpr double minLogMel = minLogHz / fSp;
    const double logStep = std::log(6.4) / 27.0;
    return hz >= minLogHz ? minLogMel + std::log(hz / minLogHz) / logStep : hz / fSp;
}

double melToHz(double mel) {
    constexpr double fSp = 200.0 / 3.0;
    constexpr double minLogMel = 1000.0 / fSp;
    const double logStep = std::log(6.4) / 27.0;
    return mel >= minLogMel ? 1000.0 * std::exp(logStep * (mel - minLogMel)) : mel * fSp;
}

double besselI0(double x) {
    double sum = 1.0;
    double term = 1.0;
    const double q = x * x / 4.0;
    for (int k = 1; k < 60; ++k) {
        term *= q / (static_cast<double>(k) * static_cast<double>(k));
        sum += term;
        if (term < sum * 1e-17) {
            break;
        }
    }
    return sum;
}

} // namespace

std::vector<float> melFilterBank() {
    std::vector<double> fPts(kMels + 2);
    const double mMin = hzToMel(kFMin);
    const double mMax = hzToMel(kFMax);
    for (std::size_t i = 0; i < fPts.size(); ++i) {
        fPts[i] = melToHz(mMin + (mMax - mMin) * static_cast<double>(i) / static_cast<double>(kMels + 1));
    }
    std::vector<float> bank(kMels * kBins, 0.0f);
    for (std::size_t m = 0; m < kMels; ++m) {
        const double lo = fPts[m];
        const double mid = fPts[m + 1];
        const double hi = fPts[m + 2];
        for (std::size_t k = 0; k < kBins; ++k) {
            const double f = (kModelRate / 2.0) * static_cast<double>(k) / static_cast<double>(kBins - 1);
            const double down = (f - lo) / (mid - lo);
            const double up = (hi - f) / (hi - mid);
            bank[m * kBins + k] = static_cast<float>(std::max(0.0, std::min(down, up)));
        }
    }
    return bank;
}

std::vector<float> resampleToModelRate(std::span<const float> mono, double inRate) {
    if (mono.empty() || inRate <= 0.0) {
        return {};
    }
    const auto in = static_cast<std::uint64_t>(std::llround(inRate));
    const auto out = static_cast<std::uint64_t>(kModelRate);
    if (in == out) {
        return {mono.begin(), mono.end()};
    }
    const std::uint64_t g = std::gcd(in, out);
    const std::uint64_t up = out / g;   // output samples per period
    const std::uint64_t down = in / g;  // input samples per period
    // Cut-off at 0.96 of the lower Nyquist; 24 zero crossings of the lower rate on each side with a Kaiser window
    // (beta 9) leave the stop band starting at that Nyquist.
    const double ratio = std::min(1.0, static_cast<double>(out) / static_cast<double>(in));
    const double cutoff = 0.96 * ratio; // in cycles per input sample, relative to input Nyquist 1.0
    constexpr int kZeroCrossings = 24;
    constexpr double kBeta = 9.0;
    const int halfWidth = static_cast<int>(std::ceil(kZeroCrossings / cutoff));
    const int taps = 2 * halfWidth + 1;
    const double i0Beta = besselI0(kBeta);

    // One filter per output phase: output sample j sits at input position j * down / up.
    std::vector<float> table(static_cast<std::size_t>(up) * static_cast<std::size_t>(taps));
    for (std::uint64_t p = 0; p < up; ++p) {
        const double frac = static_cast<double>((p * down) % up) / static_cast<double>(up); // position past floor
        for (int t = 0; t < taps; ++t) {
            const double x = static_cast<double>(t - halfWidth) - frac; // input offset from the output instant
            const double arg = x * cutoff;
            const double sinc = std::abs(arg) < 1e-12 ? 1.0
                                                      : std::sin(std::numbers::pi * arg) / (std::numbers::pi * arg);
            const double r = x / static_cast<double>(halfWidth);
            const double win = std::abs(r) >= 1.0 ? 0.0 : besselI0(kBeta * std::sqrt(1.0 - r * r)) / i0Beta;
            table[static_cast<std::size_t>(p) * static_cast<std::size_t>(taps) + static_cast<std::size_t>(t)] =
                static_cast<float>(cutoff * sinc * win);
        }
    }
    const auto outCount = static_cast<std::size_t>(
        std::llround(static_cast<double>(mono.size()) * static_cast<double>(out) / static_cast<double>(in)));
    std::vector<float> result(outCount);
    const auto n = static_cast<std::int64_t>(mono.size());
    for (std::size_t j = 0; j < outCount; ++j) {
        const std::uint64_t phase = j % up;
        const std::int64_t base = static_cast<std::int64_t>((j / up) * down + (phase * down) / up); // floor of position
        const float* f = &table[static_cast<std::size_t>(phase) * static_cast<std::size_t>(taps)];
        const std::int64_t first = base - halfWidth;
        double acc = 0.0;
        if (first >= 0 && first + taps <= n) {
            const float* s = mono.data() + first;
            for (int t = 0; t < taps; ++t) {
                acc += static_cast<double>(s[t]) * static_cast<double>(f[t]);
            }
        } else {
            for (int t = 0; t < taps; ++t) {
                const std::int64_t idx = first + t;
                if (idx >= 0 && idx < n) {
                    acc += static_cast<double>(mono[static_cast<std::size_t>(idx)]) * static_cast<double>(f[t]);
                }
            }
        }
        result[j] = static_cast<float>(acc);
    }
    return result;
}

Result<LogMel> logMelSpectrogram(std::span<const float> mono22k) {
    constexpr std::size_t pad = kFft / 2;
    if (mono22k.size() <= pad) {
        return fail("audio too short for the model's front end ({} samples at 22.05 kHz)", mono22k.size());
    }
    const std::size_t n = mono22k.size();
    LogMel out;
    out.frames = 1 + n / kHop;
    out.data.assign(out.frames * kMels, 0.0f);

    std::vector<float> window(kFft);
    for (std::size_t i = 0; i < kFft; ++i) { // torch.hann_window is periodic
        window[i] = static_cast<float>(0.5 - 0.5 * std::cos(2.0 * std::numbers::pi * static_cast<double>(i) /
                                                            static_cast<double>(kFft)));
    }
    const std::vector<float> bank = melFilterBank();
    // The triangles are narrow: keep each one's non-zero range.
    struct Range {
        std::size_t first = 0;
        std::size_t last = 0;
    };
    std::vector<Range> ranges(kMels);
    for (std::size_t m = 0; m < kMels; ++m) {
        std::size_t lo = kBins;
        std::size_t hi = 0;
        for (std::size_t k = 0; k < kBins; ++k) {
            if (bank[m * kBins + k] > 0.0f) {
                lo = std::min(lo, k);
                hi = std::max(hi, k + 1);
            }
        }
        ranges[m] = lo < hi ? Range{lo, hi} : Range{0, 0};
    }

    // Reflection without repeating the edge sample, as torch's "reflect" pad does.
    auto at = [&](std::int64_t i) -> float {
        const auto len = static_cast<std::int64_t>(n);
        if (i < 0) {
            i = -i;
        }
        if (i >= len) {
            i = 2 * (len - 1) - i;
        }
        return mono22k[static_cast<std::size_t>(i)];
    };

    analysis::RealFFT fft(kFft);
    std::vector<float> frame(kFft);
    std::vector<std::complex<float>> spec(kBins);
    std::vector<float> mag(kBins);
    constexpr float kScale = 1.0f / 32.0f; // frame-length normalisation, 1 / sqrt(1024)
    for (std::size_t f = 0; f < out.frames; ++f) {
        const auto start = static_cast<std::int64_t>(f * kHop) - static_cast<std::int64_t>(pad);
        for (std::size_t i = 0; i < kFft; ++i) {
            frame[i] = at(start + static_cast<std::int64_t>(i)) * window[i];
        }
        fft.forward(frame, spec);
        for (std::size_t k = 0; k < kBins; ++k) {
            mag[k] = std::abs(spec[k]) * kScale;
        }
        float* row = &out.data[f * kMels];
        for (std::size_t m = 0; m < kMels; ++m) {
            double acc = 0.0;
            const float* w = &bank[m * kBins];
            for (std::size_t k = ranges[m].first; k < ranges[m].last; ++k) {
                acc += static_cast<double>(mag[k]) * static_cast<double>(w[k]);
            }
            row[m] = std::log1p(1000.0f * static_cast<float>(acc));
        }
    }
    return out;
}

} // namespace avgen::music::providers::beat_this
