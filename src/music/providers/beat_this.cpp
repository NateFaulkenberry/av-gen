#include "music/providers/beat_this.hpp"

#include "music/providers/beat_this_frontend.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>

namespace avgen::music::providers::beat_this {

namespace {

float sigmoid(float x) { return 1.0f / (1.0f + std::exp(-x)); }

// The reference's `deduplicate_peaks` with width 1: a run of frames each within one frame of the running mean becomes
// their mean.
std::vector<double> dedupe(const std::vector<std::int64_t>& frames) {
    std::vector<double> out;
    if (frames.empty()) {
        return out;
    }
    double p = static_cast<double>(frames[0]);
    int c = 1;
    for (std::size_t i = 1; i < frames.size(); ++i) {
        const double p2 = static_cast<double>(frames[i]);
        if (p2 - p <= 1.0) {
            ++c;
            p += (p2 - p) / c;
        } else {
            out.push_back(p);
            p = p2;
            c = 1;
        }
    }
    out.push_back(p);
    return out;
}

// Frames whose logit is above zero and is the maximum within +-3 frames (torch max_pool1d, kernel 7, edges unpadded).
std::vector<std::int64_t> maxima(std::span<const float> x) {
    std::vector<std::int64_t> out;
    const auto n = static_cast<std::int64_t>(x.size());
    for (std::int64_t i = 0; i < n; ++i) {
        const float v = x[static_cast<std::size_t>(i)];
        if (!(v > 0.0f)) {
            continue;
        }
        float m = v;
        for (std::int64_t j = std::max<std::int64_t>(0, i - 3); j <= std::min<std::int64_t>(n - 1, i + 3); ++j) {
            m = std::max(m, x[static_cast<std::size_t>(j)]);
        }
        if (v == m) {
            out.push_back(i);
        }
    }
    return out;
}

} // namespace

std::vector<std::int64_t> chunkStarts(std::size_t frames) {
    const auto n = static_cast<std::int64_t>(frames);
    const auto chunk = static_cast<std::int64_t>(kChunkFrames);
    const auto border = static_cast<std::int64_t>(kBorderFrames);
    const std::int64_t step = chunk - 2 * border;
    std::vector<std::int64_t> starts;
    for (std::int64_t s = -border; s < n - border; s += step) { // numpy arange(-border, n - border, step)
        starts.push_back(s);
    }
    if (starts.empty()) {
        starts.push_back(-border);
    }
    if (n > step) {
        starts.back() = n - (chunk - border);
    }
    return starts;
}

void fillChunk(std::span<const float> spect, std::size_t frames, std::int64_t start, std::span<float> dst) {
    const auto n = static_cast<std::int64_t>(frames);
    const auto chunk = static_cast<std::int64_t>(kChunkFrames);
    const auto border = static_cast<std::int64_t>(kBorderFrames);
    std::fill(dst.begin(), dst.end(), 0.0f);
    constexpr std::size_t bins = kMels;
    const std::int64_t lo = std::max<std::int64_t>(start, 0);
    const std::int64_t hi = std::min(start + chunk, n);
    for (std::int64_t f = lo; f < hi; ++f) {
        std::copy_n(spect.data() + static_cast<std::size_t>(f) * bins, bins,
                    dst.data() + static_cast<std::size_t>(f - start) * bins);
    }
    // The reference pads `border` zero frames after a piece that ends inside the chunk (and `-start` before one that
    // begins inside it); that is what the zero fill gives. Past those, a short piece is repeated.
    if (start < 0 && n > 0) {
        std::int64_t at = (n - start) + border; // first frame after the right-hand zero border, in chunk coordinates
        std::int64_t src = 0;
        for (; at < chunk; ++at, src = (src + 1) % n) {
            std::copy_n(spect.data() + static_cast<std::size_t>(src) * bins, bins,
                        dst.data() + static_cast<std::size_t>(at) * bins);
        }
    }
}

ChunkJoiner::ChunkJoiner(std::size_t frames) : frames_(frames) {
    out_.beat.assign(frames, -1000.0f);
    out_.downbeat.assign(frames, -1000.0f);
    set_.assign(frames, 0);
}

void ChunkJoiner::add(std::int64_t start, std::span<const float> beat, std::span<const float> downbeat) {
    // Called in chunk order; an earlier chunk must win (the reference's keep_first), so a later one only fills frames
    // no earlier one has set.
    const auto border = static_cast<std::int64_t>(kBorderFrames);
    for (std::int64_t i = border; i < static_cast<std::int64_t>(kChunkFrames) - border; ++i) {
        const std::int64_t f = start + i;
        if (f < 0 || f >= static_cast<std::int64_t>(frames_)) {
            continue;
        }
        const auto k = static_cast<std::size_t>(f);
        if (!set_[k]) {
            set_[k] = 1;
            out_.beat[k] = beat[static_cast<std::size_t>(i)];
            out_.downbeat[k] = downbeat[static_cast<std::size_t>(i)];
        }
    }
}

FrameLogits ChunkJoiner::finish() && { return std::move(out_); }

Picks pickPeaks(std::span<const float> beatLogits, std::span<const float> downbeatLogits) {
    Picks p;
    const std::vector<double> beatFrames = dedupe(maxima(beatLogits));
    const std::vector<double> downFrames = dedupe(maxima(downbeatLogits));
    for (const double f : beatFrames) {
        p.beats.push_back(f / kFramesPerSecond);
        const auto centre = static_cast<std::int64_t>(std::llround(f));
        float best = -1000.0f;
        for (std::int64_t j = std::max<std::int64_t>(0, centre - 1);
             j <= std::min<std::int64_t>(static_cast<std::int64_t>(beatLogits.size()) - 1, centre + 1); ++j) {
            best = std::max(best, beatLogits[static_cast<std::size_t>(j)]);
        }
        p.beatLogit.push_back(best);
    }
    std::vector<double> snapped;
    for (const double d : downFrames) {
        const double t = d / kFramesPerSecond;
        if (p.beats.empty()) {
            snapped.push_back(t);
            continue;
        }
        double best = p.beats[0];
        for (const double b : p.beats) { // first nearest wins, as numpy argmin
            if (std::abs(b - t) < std::abs(best - t)) {
                best = b;
            }
        }
        snapped.push_back(best);
    }
    std::sort(snapped.begin(), snapped.end());
    snapped.erase(std::unique(snapped.begin(), snapped.end()), snapped.end());
    p.downbeats = std::move(snapped);
    return p;
}

BeatsPerBar estimateBeatsPerBar(std::span<const double> beats, std::span<const double> downbeats) {
    BeatsPerBar out;
    if (downbeats.size() < 4) {
        out.note = "too few bar lines to count the beats in a bar";
        return out;
    }
    std::map<int, int> counts;
    int bars = 0;
    for (std::size_t i = 0; i + 1 < downbeats.size(); ++i) {
        int n = 0;
        for (const double b : beats) {
            if (b >= downbeats[i] - 1e-3 && b < downbeats[i + 1] - 1e-3) {
                ++n;
            }
        }
        ++counts[n];
        ++bars;
    }
    int best = 0;
    int bestCount = 0;
    for (const auto& [n, c] : counts) {
        if (c > bestCount) {
            best = n;
            bestCount = c;
        }
    }
    const double share = static_cast<double>(bestCount) / static_cast<double>(bars);
    if (best < 2 || best > 12 || share < 0.8) {
        out.note = "the bars disagree: " + std::to_string(static_cast<int>(std::lround(share * 100.0))) +
                   "% hold " + std::to_string(best) + " beats";
        return out;
    }
    out.value = best;
    out.note = std::to_string(best) + " beats in " + std::to_string(static_cast<int>(std::lround(share * 100.0))) +
               "% of " + std::to_string(bars) + " bars";
    return out;
}

double confidenceOf(const Picks& picks, const BeatsPerBar& meter) {
    if (picks.beats.size() < 4) {
        return 0.0;
    }
    // The model's logit at a picked beat is its own log-odds that a beat is there, so sigmoid is its probability. Every
    // pick is above 50%; (p - 0.5) * 2 puts the mean on 0..1.
    double sum = 0.0;
    for (const float l : picks.beatLogit) {
        sum += 2.0 * (static_cast<double>(sigmoid(l)) - 0.5);
    }
    double c = sum / static_cast<double>(picks.beatLogit.size());
    // A grid with no bar lines, or bars that disagree on their length, is a weaker claim than the beats alone.
    if (picks.downbeats.empty() || !meter.value) {
        c *= 0.5;
    }
    return std::clamp(c, 0.0, 1.0);
}

Outcome<BeatThisResult> analyseBeatThis(FrameModel& model, std::span<const float> mono, double sampleRate,
                                        const RunControl& control) {
    const auto t0 = std::chrono::steady_clock::now();
    if (mono.empty() || sampleRate <= 0.0) {
        return unavailable("no audio to analyse");
    }
    control.report(0.0, "preparing the audio");
    const std::vector<float> m22 = resampleToModelRate(mono, sampleRate);
    if (control.cancelled()) {
        return cancelledOutcome();
    }
    control.report(0.1, "reading the audio's spectrum");
    auto mel = logMelSpectrogram(m22);
    if (!mel) {
        return unavailable(mel.error().message);
    }
    if (control.cancelled()) {
        return cancelledOutcome();
    }
    const std::vector<std::int64_t> starts = chunkStarts(mel->frames);
    ChunkJoiner joiner(mel->frames);
    std::vector<float> in(kChunkFrames * kMels);
    std::vector<float> beat(kChunkFrames);
    std::vector<float> down(kChunkFrames);
    for (std::size_t i = 0; i < starts.size(); ++i) {
        if (control.cancelled()) {
            return cancelledOutcome();
        }
        control.report(0.2 + 0.75 * static_cast<double>(i) / static_cast<double>(starts.size()), "finding the beats");
        fillChunk(mel->data, mel->frames, starts[i], in);
        if (auto r = model.predict(in, beat, down); !r) {
            return std::unexpected(r.error());
        }
        joiner.add(starts[i], beat, down);
    }
    if (control.cancelled()) {
        return cancelledOutcome();
    }
    FrameLogits logits = std::move(joiner).finish();
    // A piece shorter than a chunk was padded to one; its frames sit at chunk offset `border`, not at the start.
    BeatThisResult out;
    Picks picks = pickPeaks(logits.beat, logits.downbeat);
    out.beatsPerBar = estimateBeatsPerBar(picks.beats, picks.downbeats);
    out.confidence = confidenceOf(picks, out.beatsPerBar);
    out.beats = std::move(picks.beats);
    out.downbeats = std::move(picks.downbeats);
    out.model = model.identity();
    out.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    control.report(1.0, "done");
    return out;
}

} // namespace avgen::music::providers::beat_this
