#include "audio/stem_source.hpp"

#include "analysis/fft.hpp"
#include "audio/audio_file.hpp"

#include <fmt/format.h>
#include <miniaudio.h>

#include <algorithm>
#include <cmath>
#include <complex>
#include <numeric>
#include <optional>

namespace avgen::audio {

std::string makeStemKey(std::string_view label, std::span<const std::string> taken) {
    std::string base;
    bool pendingSeparator = false;
    for (const char raw : label) {
        const auto c = static_cast<unsigned char>(raw);
        const char lower = static_cast<char>(std::tolower(c));
        if ((lower >= 'a' && lower <= 'z') || (lower >= '0' && lower <= '9')) {
            if (pendingSeparator && !base.empty()) {
                base.push_back('_');
            }
            pendingSeparator = false;
            base.push_back(lower);
        } else {
            pendingSeparator = true;
        }
    }
    if (base.empty()) {
        base = "stem";
    }
    const auto isTaken = [&](const std::string& k) { return std::find(taken.begin(), taken.end(), k) != taken.end(); };
    if (!isTaken(base)) {
        return base;
    }
    for (int n = 2;; ++n) {
        std::string candidate = base + "_" + std::to_string(n);
        if (!isTaken(candidate)) {
            return candidate;
        }
    }
}

bool validStemKey(std::string_view key) {
    return !key.empty() && std::all_of(key.begin(), key.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    });
}

bool StemReport::hasError() const {
    return std::any_of(diagnostics.begin(), diagnostics.end(),
                       [](const StemDiagnostic& d) { return d.severity == StemSeverity::Error; });
}

std::string nativeSampleFormat(const std::filesystem::path& path) {
    // A decoder with no output format asked for reports the source's own; nothing is decoded.
    ma_decoder_config config = ma_decoder_config_init(ma_format_unknown, 0, 0);
    ma_decoder decoder{};
    if (ma_decoder_init_file(path.string().c_str(), &config, &decoder) != MA_SUCCESS) {
        return "";
    }
    ma_format format = ma_format_unknown;
    ma_uint32 channels = 0;
    ma_uint32 rate = 0;
    ma_decoder_get_data_format(&decoder, &format, &channels, &rate, nullptr, 0);
    ma_decoder_uninit(&decoder);
    switch (format) {
    case ma_format_u8: return "u8";
    case ma_format_s16: return "s16";
    case ma_format_s24: return "s24";
    case ma_format_s32: return "s32";
    case ma_format_f32: return "f32";
    default: return "";
    }
}

StemFileFacts factsOf(const AudioFile& file) {
    StemFileFacts f;
    f.sampleRate = file.sampleRate();
    f.channels = file.channels();
    f.frames = file.frameCount();
    f.format = file.path().empty() ? std::string() : nativeSampleFormat(file.path());
    for (const float v : file.interleaved()) {
        if (!std::isfinite(v)) {
            ++f.nonFinite;
            continue;
        }
        f.peak = std::max(f.peak, std::fabs(v));
        f.silent = f.silent && v == 0.0f;
    }
    f.silent = f.silent && f.nonFinite == 0;
    f.probe = stemProbe(file.mono(), file.sampleRate()); // ADR-1632
    return f;
}

StemReport checkStem(const StemSource& source, const StemFileFacts* facts, const std::string& decodeError) {
    StemReport r;
    const std::string name = source.file.filename().string();
    const auto add = [&r](StemSeverity s, std::string m) { r.diagnostics.push_back({s, std::move(m)}); };
    if (facts == nullptr) {
        add(StemSeverity::Error, fmt::format("stem '{}' ({}): cannot be decoded: {}", source.label, name,
                                             decodeError.empty() ? std::string("unknown error") : decodeError));
        return r;
    }
    r.decoded = true;
    r.sampleRate = facts->sampleRate;
    r.channels = facts->channels;
    r.frames = facts->frames;
    r.durationSeconds = facts->sampleRate > 0 ? static_cast<double>(facts->frames) / facts->sampleRate : 0.0;
    r.format = facts->format;
    r.peak = facts->peak;
    r.nonFinite = facts->nonFinite;
    r.silent = facts->silent;
    if (r.nonFinite > 0) {
        add(StemSeverity::Error,
            fmt::format("stem '{}' ({}): {} sample(s) are not finite numbers; the file is damaged", source.label, name,
                        r.nonFinite));
    }
    if (r.silent) {
        add(StemSeverity::Warning,
            fmt::format("stem '{}' ({}): every sample is silent; its signals will stay at 0", source.label, name));
    }
    return r;
}

std::vector<StemDiagnostic> mixDiagnostics(const StemSource& source, const StemReport& report, const MixFacts& mix,
                                           double toleranceSeconds) {
    std::vector<StemDiagnostic> out;
    if (!report.decoded) {
        return out;
    }
    const std::string name = source.file.filename().string();
    const auto add = [&out](StemSeverity s, std::string m) { out.push_back({s, std::move(m)}); };
    if (mix.sampleRate != 0 && mix.sampleRate != report.sampleRate) {
        add(StemSeverity::Info, fmt::format("stem '{}' ({}): {} Hz beside a {} Hz mix; analysed at its own rate "
                                            "(nothing is resampled)",
                                            source.label, name, report.sampleRate, mix.sampleRate));
    }
    if (mix.durationSeconds > 0.0) {
        const double start = source.offsetSeconds;
        const double end = source.offsetSeconds + report.durationSeconds;
        if (end <= 0.0 || start >= mix.durationSeconds) {
            add(StemSeverity::Warning,
                fmt::format("stem '{}' ({}): it lies wholly outside the mix ({:.3f}..{:.3f} s against 0..{:.3f} s); "
                            "check its offset",
                            source.label, name, start, end, mix.durationSeconds));
        } else if (std::abs(start) > toleranceSeconds || std::abs(end - mix.durationSeconds) > toleranceSeconds) {
            add(StemSeverity::Warning,
                fmt::format("stem '{}' ({}): it covers {:.3f}..{:.3f} s and the mix 0..{:.3f} s; outside its own span "
                            "it publishes nothing (its signals read 0)",
                            source.label, name, start, end, mix.durationSeconds));
        }
    }
    return out;
}

// ---- the stem-set check (ADR-1632) ---------------------------------------------------------------------------------

std::uint32_t stemProbeFactor(std::uint32_t sampleRate) {
    return std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(static_cast<double>(sampleRate) / kStemProbeHz)));
}

StemProbeWriter::StemProbeWriter(std::uint32_t sampleRate)
    : factor_(stemProbeFactor(sampleRate))
    , rate_(sampleRate > 0 ? static_cast<double>(sampleRate) / static_cast<double>(stemProbeFactor(sampleRate)) : 0.0) {}

void StemProbeWriter::push(std::span<const float> mono) {
    for (const float v : mono) {
        sum_ += std::isfinite(v) ? static_cast<double>(v) : 0.0;
        if (++count_ == factor_) {
            probe_.push_back(static_cast<float>(sum_ / static_cast<double>(factor_)));
            sum_ = 0.0;
            count_ = 0;
        }
    }
}

std::vector<float> stemProbe(std::span<const float> mono, std::uint32_t sampleRate) {
    StemProbeWriter w(sampleRate);
    w.push(mono);
    return w.take();
}

namespace {

// Solves the n x n system a x = b in place (Gaussian elimination, partial pivoting). A singular column reads 0.
std::vector<double> solve(std::vector<double> a, std::vector<double> b, std::size_t n) {
    std::vector<double> x(n, 0.0);
    std::vector<bool> dead(n, false);
    for (std::size_t c = 0; c < n; ++c) {
        std::size_t pivot = c;
        for (std::size_t r = c + 1; r < n; ++r) {
            if (std::abs(a[r * n + c]) > std::abs(a[pivot * n + c])) {
                pivot = r;
            }
        }
        if (std::abs(a[pivot * n + c]) < 1e-12) {
            dead[c] = true;
            continue;
        }
        if (pivot != c) {
            for (std::size_t k = 0; k < n; ++k) {
                std::swap(a[c * n + k], a[pivot * n + k]);
            }
            std::swap(b[c], b[pivot]);
        }
        for (std::size_t r = 0; r < n; ++r) {
            if (r == c) {
                continue;
            }
            const double f = a[r * n + c] / a[c * n + c];
            for (std::size_t k = c; k < n; ++k) {
                a[r * n + k] -= f * a[c * n + k];
            }
            b[r] -= f * b[c];
        }
    }
    for (std::size_t c = 0; c < n; ++c) {
        x[c] = dead[c] ? 0.0 : b[c] / a[c * n + c];
    }
    return x;
}

// Sums in single precision over short runs, eight at a time, so the compiler can use its vector registers; the runs add
// up in double.
double dot(std::span<const float> x, std::span<const float> y) {
    constexpr std::size_t kLanes = 8;
    constexpr std::size_t kRun = 4096;
    const std::size_t n = std::min(x.size(), y.size());
    double total = 0.0;
    for (std::size_t from = 0; from < n; from += kRun) {
        const std::size_t to = std::min(n, from + kRun);
        float lanes[kLanes] = {};
        std::size_t k = from;
        for (; k + kLanes <= to; k += kLanes) {
            for (std::size_t l = 0; l < kLanes; ++l) {
                lanes[l] += x[k + l] * y[k + l];
            }
        }
        for (; k < to; ++k) {
            lanes[0] += x[k] * y[k];
        }
        for (const float lane : lanes) {
            total += static_cast<double>(lane);
        }
    }
    return total;
}

double energy(std::span<const float> v) {
    return dot(v, v);
}

// ---- where one probe sits in another (ADR-3205) ---------------------------------------------------------------

constexpr std::size_t kLagCoarse = 4;         // the coarse pass runs at a quarter of the probe's rate
constexpr double kOtherPlaceSeconds = 0.06;   // a second match nearer than this is the same place
constexpr double kClearMatch = 0.5;           // a match below this is not an answer
constexpr double kClearMargin = 0.1;          // nor is one that beats the next place by less than this
constexpr double kStayMargin = 0.02;          // the current place wins unless another beats it by this
constexpr double kWeakMatch = 0.2;            // below this nothing was found at all
constexpr double kSetFits = 0.15;             // stems added together fit their own mix better than this, however it was
                                              // processed (0.4 on heavily processed ones), and another song's far worse
                                              // (0.03 at most in six real pairs)
constexpr double kCleanMix = 0.8;             // a match this good means the mix did little to it, so a stray stem is worth a warning
constexpr double kLoudShare = 0.05;           // ... if it is loud enough to be missed: this share of the stems' energy
constexpr double kMinOverlapEnergy = 0.4;     // a place must keep this share of the stem inside the mix

struct Place {
    std::int64_t lag = 0; // probe samples to move `x` later
    double r = 0.0;       // normalised correlation over what overlaps there
};

struct LagSearch {
    Place here;   // at lag 0
    Place best;
    Place second; // the best place that is not `best`
    [[nodiscard]] bool stays() const { return here.r >= best.r - kStayMargin; }
    [[nodiscard]] bool clear() const { return best.r >= kClearMatch && best.r - second.r >= kClearMargin; }
};

std::vector<float> boxed(std::span<const float> v, std::size_t factor) {
    std::vector<float> out(v.size() / factor, 0.0f);
    for (std::size_t c = 0; c < out.size(); ++c) {
        float sum = 0.0f;
        for (std::size_t k = 0; k < factor; ++k) {
            sum += v[c * factor + k];
        }
        out[c] = sum / static_cast<float>(factor);
    }
    return out;
}

// The stretches a match is read on: the loudest second of `x` in each of kReadSpans equal spans, so the whole song has a
// say and a long one costs no more than a short one.
constexpr std::size_t kReadSpans = 48;

std::vector<std::span<const float>> readStretches(std::span<const float> x, double rate) {
    const auto block = static_cast<std::size_t>(std::llround(rate));
    const std::size_t blocks = std::max<std::size_t>(1, x.size() / block);
    const std::size_t spans = std::min(kReadSpans, blocks);
    std::vector<std::span<const float>> out;
    for (std::size_t s = 0; s < spans; ++s) {
        std::span<const float> loudest;
        double most = 0.0;
        for (std::size_t b = s * blocks / spans; b < (s + 1) * blocks / spans; ++b) {
            const auto v = x.subspan(b * block, std::min(block, x.size() - b * block));
            if (const double e = energy(v); e > most) {
                most = e;
                loudest = v;
            }
        }
        if (!loudest.empty()) {
            out.push_back(loudest);
        }
    }
    return out;
}

// Normalised correlation of those stretches of `x`, moved `lag` samples later, against `y`, over what overlaps it.
double matchAt(std::span<const float> x, const std::vector<std::span<const float>>& stretches, std::span<const float> y,
               std::int64_t lag) {
    double xy = 0.0;
    double xx = 0.0;
    double yy = 0.0;
    double all = 0.0;
    for (const auto& v : stretches) {
        const std::int64_t start = (v.data() - x.data()) + lag;
        const double e = energy(v);
        all += e;
        if (start < 0 || start + static_cast<std::int64_t>(v.size()) > static_cast<std::int64_t>(y.size())) {
            continue;
        }
        const auto ys = y.subspan(static_cast<std::size_t>(start), v.size());
        xy += dot(v, ys);
        xx += e;
        yy += energy(ys);
    }
    return xx > kMinOverlapEnergy * all && yy > 1e-12 ? xy / std::sqrt(xx * yy) : 0.0;
}

// The places within +-maxLag at which `x` best matches `y`: every lag at a quarter of the rate through one FFT (the
// whole song at once, so ten seconds each way costs no more than half a second did), then sample by sample round the
// two best and round 0. Nothing when either is silent.
std::optional<LagSearch> searchLag(std::span<const float> x, std::span<const float> y, std::int64_t maxLag, double rate) {
    if (!(energy(x) > 1e-12) || !(energy(y) > 1e-12)) {
        return std::nullopt;
    }
    const std::vector<std::span<const float>> stretches = readStretches(x, rate);
    const std::vector<float> cx = boxed(x, kLagCoarse);
    const std::vector<float> cy = boxed(y, kLagCoarse);
    const std::int64_t span = maxLag / static_cast<std::int64_t>(kLagCoarse);
    std::size_t size = 2;
    while (size < std::max(cx.size(), cy.size()) + static_cast<std::size_t>(span) + 1) {
        size *= 2;
    }
    // c[lag] = sum x[k] y[k + lag], as the inverse transform of conj(X) Y. With only a forward real transform, that
    // inverse at n and -n is Re F +- Im F of the real sequence Re C + Im C (C is Hermitian).
    analysis::RealFFT fft(size);
    std::vector<float> time(size, 0.0f);
    std::vector<std::complex<float>> fx(fft.binCount());
    std::vector<std::complex<float>> fy(fft.binCount());
    std::copy(cx.begin(), cx.end(), time.begin());
    fft.forward(time, fx);
    std::fill(time.begin(), time.end(), 0.0f);
    std::copy(cy.begin(), cy.end(), time.begin());
    fft.forward(time, fy);
    for (std::size_t k = 0; k < fft.binCount(); ++k) {
        const std::complex<float> c = std::conj(fx[k]) * fy[k];
        time[k] = c.real() + c.imag();
        if (k != 0 && k != size / 2) {
            time[size - k] = c.real() - c.imag();
        }
    }
    fft.forward(time, fx);
    // Energies of the overlaps, from running sums.
    const auto running = [](const std::vector<float>& v) {
        std::vector<double> sum(v.size() + 1, 0.0);
        for (std::size_t k = 0; k < v.size(); ++k) {
            sum[k + 1] = sum[k] + static_cast<double>(v[k]) * static_cast<double>(v[k]);
        }
        return sum;
    };
    const std::vector<double> ex = running(cx);
    const std::vector<double> ey = running(cy);
    std::vector<double> r(static_cast<std::size_t>(2 * span + 1), 0.0);
    for (std::int64_t lag = -span; lag <= span; ++lag) {
        const std::int64_t from = std::max<std::int64_t>(0, -lag);
        const std::int64_t to =
            std::min(static_cast<std::int64_t>(cx.size()), static_cast<std::int64_t>(cy.size()) - lag);
        if (to <= from) {
            continue;
        }
        const double xx = ex[static_cast<std::size_t>(to)] - ex[static_cast<std::size_t>(from)];
        const double yy = ey[static_cast<std::size_t>(to + lag)] - ey[static_cast<std::size_t>(from + lag)];
        if (!(xx > kMinOverlapEnergy * ex.back()) || !(yy > 1e-12)) {
            continue;
        }
        const std::complex<float> f = fx[static_cast<std::size_t>(std::abs(lag))];
        const double xy = static_cast<double>(lag >= 0 ? f.real() + f.imag() : f.real() - f.imag()) /
                          static_cast<double>(size);
        r[static_cast<std::size_t>(lag + span)] = xy / std::sqrt(xx * yy);
    }
    // The coarse best, and the best that is another place.
    const auto apart = static_cast<std::int64_t>(std::llround(kOtherPlaceSeconds * rate / static_cast<double>(kLagCoarse)));
    const auto top = [&](std::optional<std::int64_t> not_) {
        std::int64_t best = 0;
        double value = -2.0;
        for (std::int64_t lag = -span; lag <= span; ++lag) {
            const double v = r[static_cast<std::size_t>(lag + span)];
            if (v > value && (!not_ || std::abs(lag - *not_) > apart)) {
                value = v;
                best = lag;
            }
        }
        return best;
    };
    const auto refine = [&](std::int64_t coarse) {
        const std::int64_t centre = coarse * static_cast<std::int64_t>(kLagCoarse);
        Place out{centre, -2.0};
        for (std::int64_t lag = centre - static_cast<std::int64_t>(kLagCoarse); lag <= centre + static_cast<std::int64_t>(kLagCoarse); ++lag) {
            const double v = matchAt(x, stretches, y, lag);
            if (v > out.r) {
                out = {lag, v};
            }
        }
        return out;
    };
    LagSearch found;
    found.here = {0, matchAt(x, stretches, y, 0)};
    const std::int64_t first = top(std::nullopt);
    found.best = refine(first);
    found.second = refine(top(first));
    if (found.second.r > found.best.r) {
        std::swap(found.best, found.second);
    }
    if (found.here.r >= found.best.r) {
        found.best = found.here;
    }
    return found;
}

std::string laterOrEarlier(double seconds) {
    return fmt::format("{:.1f} ms {}", std::abs(seconds) * 1000.0, seconds > 0.0 ? "later" : "earlier");
}

} // namespace

StemSetCheck checkStemSet(std::span<const StemSetMember> members, const MixProbe& mix) {
    StemSetCheck out;
    const std::size_t n = members.size();
    out.perStem.resize(n);
    out.gains.assign(n, 0.0f);
    out.lagSeconds.assign(n, 0.0);
    out.match.assign(n, 0.0f);
    out.offer.assign(n, false);
    const auto add = [&](std::size_t i, StemSeverity s, std::string m) { out.perStem[i].push_back({s, std::move(m)}); };
    const auto nameOf = [&](std::size_t i) {
        return fmt::format("stem '{}' ({})", members[i].source->label, members[i].source->file.filename().string());
    };

    // Channels: info only (a stem is analysed as mono; its width needs two channels).
    for (std::size_t i = 0; i < n; ++i) {
        const StemSetMember& m = members[i];
        if (m.source == nullptr || m.report == nullptr || !m.report->decoded || mix.channels == 0) {
            continue;
        }
        if (m.report->channels != mix.channels) {
            add(i, StemSeverity::Info,
                fmt::format("{}: {} channel(s) beside a {}-channel mix; analysed as mono{}", nameOf(i),
                            m.report->channels, mix.channels,
                            m.report->channels < 2 ? " (its width reads 0)" : ""));
        }
    }

    // The members that take part: decoded, at the mix's rate, with a probe.
    std::vector<std::size_t> part;
    for (std::size_t i = 0; i < n; ++i) {
        const StemSetMember& m = members[i];
        if (m.source != nullptr && m.report != nullptr && m.report->decoded && !m.probe.empty() &&
            mix.sampleRate != 0 && m.report->sampleRate == mix.sampleRate) {
            part.push_back(i);
        }
    }
    if (part.empty() || mix.probe.empty()) {
        return out;
    }
    const double rate = static_cast<double>(mix.sampleRate) / static_cast<double>(stemProbeFactor(mix.sampleRate));
    const std::size_t length = mix.probe.size();
    const double mixEnergy = energy(mix.probe);
    if (!(mixEnergy > 1e-9)) {
        return out; // a silent mix: nothing to align against
    }
    const std::size_t np = part.size();
    const auto toSamples = [&](double seconds) { return static_cast<std::int64_t>(std::llround(seconds * rate)); };
    // The search's timeline: the mix's, with the search's reach on each side, so a stem's audio from beyond the mix's
    // ends can come into it.
    const std::int64_t maxLag = toSamples(kStemProbeMaxLagSeconds);
    const auto reach = static_cast<std::size_t>(maxLag);
    std::vector<float> wideMix(length + 2 * reach, 0.0f);
    std::copy(mix.probe.begin(), mix.probe.end(), wideMix.begin() + static_cast<std::ptrdiff_t>(reach));
    // Member p on that timeline at `offsetSeconds`.
    const auto placeAt = [&](std::size_t p, double offsetSeconds) {
        std::vector<float> v(wideMix.size(), 0.0f);
        const std::span<const float> probe = members[part[p]].probe;
        const std::int64_t shift = toSamples(offsetSeconds) + maxLag;
        for (std::size_t k = 0; k < probe.size(); ++k) {
            const std::int64_t at = static_cast<std::int64_t>(k) + shift;
            if (at >= 0 && at < static_cast<std::int64_t>(v.size())) {
                v[static_cast<std::size_t>(at)] = probe[k];
            }
        }
        return v;
    };
    // The mix fitted as a weighted sum of the stems at given offsets (least squares: a mix has faders; a small ridge
    // keeps a silent stem at 0), and what is left of it.
    struct Fit {
        std::vector<std::vector<float>> placed;
        std::vector<double> gains;
        std::vector<float> residual;
        double residualDb = 0.0;
    };
    const auto fitAt = [&](const std::vector<double>& offsets) {
        Fit fit;
        for (std::size_t p = 0; p < np; ++p) {
            fit.placed.push_back(placeAt(p, offsets[p]));
        }
        const auto within = [&](const std::vector<float>& v) { return std::span<const float>(v).subspan(reach, length); };
        std::vector<double> a(np * np, 0.0);
        std::vector<double> b(np, 0.0);
        for (std::size_t p = 0; p < np; ++p) {
            for (std::size_t q = p; q < np; ++q) {
                a[p * np + q] = a[q * np + p] = dot(within(fit.placed[p]), within(fit.placed[q]));
            }
            a[p * np + p] += 1e-9 * mixEnergy;
            b[p] = dot(within(fit.placed[p]), mix.probe);
        }
        fit.gains = solve(a, b, np);
        fit.residual = wideMix;
        for (std::size_t p = 0; p < np; ++p) {
            for (std::size_t k = reach; k < reach + length; ++k) {
                fit.residual[k] -= static_cast<float>(fit.gains[p]) * fit.placed[p][k];
            }
        }
        fit.residualDb = 10.0 * std::log10(std::max(energy(within(fit.residual)), 1e-20) / mixEnergy);
        return fit;
    };

    std::vector<double> offsets;
    for (const std::size_t i : part) {
        offsets.push_back(members[i].source->offsetSeconds);
    }
    Fit fit = fitAt(offsets);
    for (std::size_t p = 0; p < np; ++p) {
        out.gains[part[p]] = static_cast<float>(fit.gains[p]);
    }
    out.residualDb = fit.residualDb;
    out.measured = true;
    out.set.push_back({StemSeverity::Info,
                       fmt::format("stems: {} of {} sum to the mix with a residual {:.1f} dB below it{}", np, n,
                                   -out.residualDb,
                                   out.residualDb > -20.0 ? " (an incomplete set leaves the rest of the mix; a "
                                                            "misaligned one leaves its stems)"
                                                          : "")});

    std::vector<std::size_t> heard; // the members that sound
    for (std::size_t p = 0; p < np; ++p) {
        if (energy(members[part[p]].probe) > 1e-12) {
            heard.push_back(p);
        }
    }

    // The set first: stems of one export share one start, so the stems added together are looked for as one signal --
    // moved as they stand, or all at one offset when their offsets differ. It is the strongest evidence there is: what
    // one stem leaves open (a loop, a held note) another settles.
    bool moved = false;       // the set fits clearly at `offsets`, which are not the members' own
    bool stopThere = false;   // the set has said what there is to say
    double shared = 0.0;      // the move the members have in common, or the one offset they share
    bool sharedIsOffset = false;
    double setMatch = 0.0;
    double setHere = 0.0;
    if (heard.size() >= 2) {
        const auto sumOf = [&](const std::vector<double>& at) {
            std::vector<float> sum(wideMix.size(), 0.0f);
            for (const std::size_t p : heard) {
                const std::vector<float> v = placeAt(p, at[p]);
                for (std::size_t k = 0; k < sum.size(); ++k) {
                    sum[k] += v[k];
                }
            }
            return sum;
        };
        const auto asTheyStand = searchLag(sumOf(offsets), wideMix, maxLag, rate);
        const bool differ = std::any_of(heard.begin(), heard.end(), [&](std::size_t p) {
            return toSamples(offsets[p]) != toSamples(offsets[heard.front()]);
        });
        std::optional<LagSearch> together;
        if (differ && asTheyStand && !asTheyStand->stays()) {
            together = searchLag(sumOf(std::vector<double>(np, 0.0)), wideMix, maxLag, rate);
        }
        if (asTheyStand) {
            setHere = asTheyStand->here.r;
            const bool useTogether = together && together->clear() && together->best.r > asTheyStand->best.r + kStayMargin;
            const LagSearch& found = useTogether ? *together : *asTheyStand;
            setMatch = found.best.r;
            if (!useTogether && found.stays()) {
                // Where they are is as good a place as any.
            } else if (found.clear()) {
                const double move = static_cast<double>(found.best.lag) / rate;
                std::vector<double> there = offsets;
                for (double& o : there) {
                    o = useTogether ? move : o + move;
                }
                // The stems weighed one by one must agree with their sum: one stem out of place pulls the sum's best
                // place towards its own (all the way, when it is the loudest). Moving them all has to explain more of
                // the mix than leaving them, and than moving any one of them alone.
                Fit then = fitAt(there);
                bool allMove = then.residualDb < fit.residualDb;
                for (std::size_t k = 0; allMove && k < heard.size(); ++k) {
                    std::vector<double> one = offsets;
                    one[heard[k]] = there[heard[k]];
                    allMove = then.residualDb < fitAt(one).residualDb;
                }
                if (allMove) {
                    moved = true;
                    sharedIsOffset = useTogether;
                    shared = move;
                    offsets = std::move(there);
                    fit = std::move(then);
                }
            } else if (found.best.r >= kSetFits &&
                       std::abs(static_cast<double>(found.best.lag) / rate) > kOtherPlaceSeconds) {
                stopThere = true;
                out.set.push_back(
                    {StemSeverity::Warning,
                     fmt::format("the stems may not line up with the mix, and AV Gen is not sure where they belong: {:.3f} s "
                                 "and {:.3f} s from where they are fit about equally well (match {:.2f} and {:.2f}, {:.2f} "
                                 "where they are). Check their offsets by ear",
                                 static_cast<double>(found.best.lag) / rate, static_cast<double>(found.second.lag) / rate,
                                 found.best.r, found.second.r, setHere)});
            }
        }
    }

    // Then each stem, against what the others leave of the mix there (the residual plus its own fitted part).
    struct Finding {
        std::size_t p = 0;
        LagSearch search;
    };
    std::vector<Finding> elsewhere; // clearly fits at another place
    std::vector<Finding> open;      // seems to belong elsewhere, but not clearly
    std::vector<Finding> nowhere;   // fits nothing
    if (!stopThere) {
        for (const std::size_t p : heard) {
            std::vector<float> target = fit.residual;
            for (std::size_t k = reach; k < reach + length; ++k) {
                target[k] += static_cast<float>(fit.gains[p]) * fit.placed[p][k];
            }
            const auto found = searchLag(fit.placed[p], target, maxLag, rate);
            if (!found) {
                continue;
            }
            out.match[part[p]] = static_cast<float>(std::max(found->best.r, 0.0));
            const bool near = std::abs(static_cast<double>(found->best.lag) / rate) <= kOtherPlaceSeconds;
            if (found->best.r < kWeakMatch) {
                nowhere.push_back({p, *found});
            } else if (found->stays() || std::abs(found->best.lag) < 2) {
                continue;
            } else if (found->clear() || (near && found->best.r >= kClearMatch)) {
                elsewhere.push_back({p, *found});
            } else if (found->best.r - found->here.r >= kClearMargin && found->best.r >= kClearMatch) {
                open.push_back({p, *found});
            } else if (found->here.r < kWeakMatch) {
                nowhere.push_back({p, *found});
            }
        }
    }

    // The sum: stems that fit nowhere, together or alone, are not this mix's.
    if (!moved && !stopThere && heard.size() >= 2 && elsewhere.empty() && setMatch < kSetFits) {
        out.set.push_back({StemSeverity::Warning,
                           fmt::format("the stems added together do not fit the mix (match {:.2f}) anywhere within "
                                       "{:.0f} s of their offsets: they may belong to another song or another version "
                                       "of this one, or start further away than that",
                                       std::max(setMatch, 0.0), kStemProbeMaxLagSeconds)});
        return out;
    }

    if (moved) {
        const bool agreed = std::none_of(elsewhere.begin(), elsewhere.end(), [&](const Finding& f) {
            return std::abs(static_cast<double>(f.search.best.lag) / rate) > kOtherPlaceSeconds;
        });
        std::string where;
        if (sharedIsOffset) {
            where = fmt::format("the stems start together, and all of them fit the mix at the offset {:.4f} s (match {:.2f} "
                                "there, {:.2f} at the offsets they have now)",
                                shared, setMatch, setHere);
        } else {
            where = fmt::format("the stems start together, and they fit the mix {} than their offsets put them (match {:.2f} "
                                "there, {:.2f} where they are now)",
                                laterOrEarlier(shared), setMatch, setHere);
        }
        if (agreed) {
            // One export, one start: a stem the check could not hear (silent, another rate) moves with its set.
            for (std::size_t i = 0; i < n; ++i) {
                if (members[i].source != nullptr) {
                    out.lagSeconds[i] = sharedIsOffset ? shared - members[i].source->offsetSeconds : shared;
                }
            }
            out.offer.assign(n, true);
            out.sharedOffer = true;
        }
        out.set.push_back({StemSeverity::Warning, where});
    }
    for (const Finding& f : elsewhere) {
        const std::size_t i = part[f.p];
        const double lagSeconds = static_cast<double>(f.search.best.lag) / rate;
        if (heard.size() > 1 && f.search.best.r < kCleanMix && std::abs(lagSeconds) <= kOtherPlaceSeconds) {
            add(i, StemSeverity::Info,
                fmt::format("{}: it sits {} than the other stems do in this mix; the effects on a mix can do that",
                            nameOf(i), laterOrEarlier(lagSeconds)));
            continue;
        }
        const double aligned = offsets[f.p] + lagSeconds;
        const bool alone = heard.size() == 1;
        if (!moved) {
            out.lagSeconds[i] = lagSeconds;
            out.offer[i] = alone; // one stem against the rest of its set is a question for a person
        }
        add(i, StemSeverity::Warning,
            fmt::format("{}: it lines up with the mix {} than {} (correlation {:.2f} there, {:.2f} at {}); the offset that "
                        "aligns it is {:.4f} s{}",
                        nameOf(i), laterOrEarlier(lagSeconds), moved ? "the other stems do" : "its offset puts it",
                        f.search.best.r, f.search.here.r, moved ? "theirs" : "its offset", aligned,
                        alone ? ""
                              : ". It disagrees with the others: stems of one export start together, so check that this "
                                "one is the right file before you move it"));
    }
    for (const Finding& f : open) {
        const std::size_t i = part[f.p];
        add(i, StemSeverity::Warning,
            fmt::format("{}: it may not line up with the mix, and AV Gen is not sure where it belongs: {:.3f} s and {:.3f} "
                        "s from {} fit about equally well (correlation {:.2f} and {:.2f}). Check its offset by ear",
                        nameOf(i), static_cast<double>(f.search.best.lag) / rate,
                        static_cast<double>(f.search.second.lag) / rate,
                        moved ? "where the other stems belong" : "its offset", f.search.best.r, f.search.second.r));
    }
    for (const Finding& f : nowhere) {
        const std::size_t i = part[f.p];
        double all = 0.0;
        for (const std::size_t p : heard) {
            all += energy(members[part[p]].probe);
        }
        if (heard.size() > 1 && (setMatch < kCleanMix || energy(members[i].probe) < kLoudShare * all)) {
            add(i, StemSeverity::Info,
                fmt::format("{}: too quiet in this mix, or too changed by it, to be checked on its own (correlation {:.2f}); "
                            "it is taken to start with the other stems",
                            nameOf(i), std::max(f.search.best.r, 0.0)));
            continue;
        }
        add(i, StemSeverity::Warning,
            fmt::format("{}: it does not match the mix within +-{:.0f} s of its offset (correlation {:.2f}): another "
                        "song's stem, or an offset further out; check its offset",
                        nameOf(i), kStemProbeMaxLagSeconds, std::max(f.search.best.r, 0.0)));
    }
    return out;
}

} // namespace avgen::audio
