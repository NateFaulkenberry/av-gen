#include "contact/sounds.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace avgen::contact {

namespace {

constexpr double kTau = 6.283185307179586;

struct Dice {
    std::uint32_t state;
    explicit Dice(std::uint32_t seed) : state(seed * 747796405u + 2891336453u) {}
    double next() { // 0..1
        state = state * 747796405u + 2891336453u;
        std::uint32_t w = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
        w = (w >> 22u) ^ w;
        return static_cast<double>(w) / 4294967296.0;
    }
    double around(double middle, double spread) { return middle * (1.0 + spread * (2.0 * next() - 1.0)); }
};

// A two-pole band (the state variable filter), whose middle may move from sample to sample.
struct Band {
    double low = 0.0, band = 0.0;
    double step(double in, double hz, double narrow, double rate) {
        const double g = std::tan(0.5 * kTau * std::min(hz, 0.45 * rate) / rate);
        const double k = 1.0 / narrow;
        const double v1 = (band + g * (in - low)) / (1.0 + g * (g + k));
        const double v2 = low + g * v1;
        band = 2.0 * v1 - band;
        low = 2.0 * v2 - low;
        return v1 * k;
    }
};

struct Take {
    std::vector<double> out;
    double rate;
    Take(double seconds, std::uint32_t sampleRate) : out(static_cast<std::size_t>(seconds * sampleRate), 0.0), rate(sampleRate) {}

    // A tone that slides from one height to another as it dies.
    void tone(double at, double from, double to, double slide, double dies, double level) {
        double phase = 0.0;
        for (auto i = static_cast<std::size_t>(at * rate); i < out.size(); ++i) {
            const double t = std::max(0.0, static_cast<double>(i) / rate - at);
            const double fade = std::exp(-t / dies);
            if (fade < 1e-4) {
                return;
            }
            phase += (to + (from - to) * std::exp(-t / slide)) / rate;
            out[i] += level * fade * std::min(1.0, t / 0.002) * std::sin(kTau * phase);
        }
    }
    // Noise in a band that slides, dying the same way.
    void noise(Dice& dice, double at, double from, double to, double slide, double narrow, double comes, double dies, double level) {
        Band filter;
        for (auto i = static_cast<std::size_t>(at * rate); i < out.size(); ++i) {
            const double t = std::max(0.0, static_cast<double>(i) / rate - at);
            const double fade = std::exp(-t / dies);
            if (fade < 1e-4) {
                return;
            }
            const double hz = to + (from - to) * std::exp(-t / slide);
            out[i] += level * fade * std::min(1.0, t / comes) * filter.step(2.0 * dice.next() - 1.0, hz, narrow, rate);
        }
    }
    [[nodiscard]] std::vector<float> done() const {
        const std::size_t fade = std::max<std::size_t>(1, std::min(out.size(), static_cast<std::size_t>(0.02 * rate)));
        std::vector<float> samples(out.size());
        for (std::size_t i = 0; i < out.size(); ++i) { // to nothing, whatever is left
            const double left = static_cast<double>(out.size() - 1 - i) / static_cast<double>(fade);
            samples[i] = static_cast<float>(out[i] * std::min(1.0, left));
        }
        return samples;
    }
};

double mix(double soft, double hard, double t) { return soft + (hard - soft) * t; }

void step(Take& s, Dice& d, const SoundShape& a, double pitch) {
    const double h = a.hardness;
    const double f = mix(0.6, 1.0, a.force);
    // The heel, then the ball of the foot.
    const double ball = d.around(mix(0.085, 0.055, a.force), 0.15);
    for (const auto& [at, level] : {std::pair{0.0, 1.0}, std::pair{ball, mix(0.55, 0.4, h)}}) {
        s.tone(at, d.around(mix(135, 240, h), 0.08) * pitch, mix(62, 150, h) * pitch, 0.02, mix(0.045, 0.022, h), level * 0.9);
        s.noise(d, at, d.around(mix(520, 2600, h), 0.12) * pitch * f, mix(300, 1500, h) * pitch * f, 0.03, mix(0.8, 1.3, h), 0.003,
                mix(0.05, 0.014, h), level * mix(1.1, 1.5, h));
    }
    // What gives way underfoot: many small crushings, on soft ground only.
    const int grains = static_cast<int>(mix(26, 0, std::min(1.0, h * 1.6)));
    for (int i = 0; i < grains; ++i) {
        const double at = 0.01 + 0.17 * d.next() * d.next();
        const double hz = d.around(2100, 0.5) * pitch;
        const double dies = d.around(0.006, 0.5);
        s.noise(d, at, hz, hz, 1.0, 2.5, 0.001, dies, 0.22 * d.next() * f);
    }
}

void thud(Take& s, Dice& d, const SoundShape& a, double pitch) {
    const double h = a.hardness;
    s.tone(0.0, d.around(mix(120, 170, h), 0.06) * pitch, mix(46, 70, h) * pitch, 0.035, mix(0.13, 0.08, h), 1.0);
    s.noise(d, 0.0, mix(420, 1500, h) * pitch, mix(140, 420, h) * pitch, 0.05, 0.7, 0.003, mix(0.10, 0.05, h), 1.3 * mix(0.6, 1.0, a.force));
    const int grains = static_cast<int>(mix(18, 5, h));
    for (int i = 0; i < grains; ++i) { // what it knocked loose
        const double hz = d.around(mix(1500, 3200, h), 0.5) * pitch;
        const double at = 0.04 + 0.35 * d.next() * d.next();
        const double dies = d.around(0.008, 0.5);
        s.noise(d, at, hz, hz, 1.0, 2.5, 0.001, dies, 0.14 * d.next());
    }
}

void rustle(Take& s, Dice& d, const SoundShape& a, double pitch) {
    // Leaves over one another: short brushes, thick at first and then fewer.
    const int brushes = static_cast<int>(mix(26, 48, a.force));
    for (int i = 0; i < brushes; ++i) {
        const double u = d.next();
        const double at = 0.5 * u * std::sqrt(u);
        const double hz = d.around(mix(3000, 4600, a.hardness), 0.4) * pitch * mix(0.8, 1.0, a.force);
        const double to = hz * d.around(0.85, 0.15);
        const double dies = d.around(0.022, 0.6);
        s.noise(d, at, hz, to, 0.03, 1.4, 0.006, dies, (0.25 + 0.75 * d.next()) * (1.0 - 0.6 * u));
    }
}

void splash(Take& s, Dice& d, const SoundShape& a, double pitch) {
    s.tone(0.0, d.around(230, 0.1) * pitch, 95 * pitch, 0.03, 0.05, 0.5 * mix(0.6, 1.0, a.force));
    s.noise(d, 0.0, d.around(2600, 0.15) * pitch * mix(0.6, 1.0, a.force), 850 * pitch, 0.09, 0.7, 0.006, mix(0.07, 0.13, a.force), 1.0);
    s.noise(d, 0.05, 5200 * pitch, 3600 * pitch, 0.2, 0.9, 0.05, 0.12, 0.3 * a.force); // the spray coming down
    const int bubbles = static_cast<int>(mix(5, 12, a.force));
    for (int i = 0; i < bubbles; ++i) { // each rises in pitch as it closes
        const double hz = d.around(780, 0.55) * pitch;
        const double at = 0.05 + 0.5 * d.next();
        const double to = hz * d.around(1.5, 0.15);
        const double dies = d.around(0.022, 0.4);
        s.tone(at, hz, to, 0.03, dies, 0.14 + 0.22 * d.next());
    }
}

void chime(Take& s, Dice& d, const SoundShape& a, double pitch) {
    // One of three notes that agree with one another, a glass bar's overtones over it, and a soft start.
    constexpr std::array<double, 3> kNotes = {1.0, 1.5, 2.0};
    const double hz = 784.0 * pitch * kNotes[static_cast<std::size_t>(d.next() * 3.0) % 3];
    constexpr std::array<double, 4> kOver = {1.0, 2.76, 5.40, 8.93};
    constexpr std::array<double, 4> kLevel = {1.0, 0.32, 0.12, 0.04};
    constexpr std::array<double, 4> kDies = {0.42, 0.20, 0.09, 0.04};
    for (std::size_t i = 0; i < kOver.size(); ++i) {
        const double bright = i == 0 ? 1.0 : mix(0.4, 1.0, a.force) * mix(0.6, 1.4, a.hardness);
        s.tone(0.0, hz * kOver[i], hz * kOver[i], 1.0, d.around(kDies[i], 0.1), kLevel[i] * bright);
        s.tone(0.0, hz * kOver[i] * 1.0035, hz * kOver[i] * 1.0035, 1.0, kDies[i], 0.35 * kLevel[i] * bright); // it shimmers
    }
}

} // namespace

const char* soundName(Sound sound) {
    constexpr std::array<const char*, kSoundCount> names = {"step", "thud", "rustle", "splash", "chime"};
    return names[static_cast<std::size_t>(sound)];
}

double soundSeconds(Sound sound) {
    constexpr std::array<double, kSoundCount> seconds = {0.35, 0.7, 0.65, 0.8, 1.8};
    return seconds[static_cast<std::size_t>(sound)];
}

std::vector<float> makeSound(const SoundShape& shape, std::uint32_t sampleRate) {
    Dice dice(shape.seed);
    SoundShape a = shape;
    a.hardness = std::clamp(a.hardness, 0.0f, 1.0f);
    a.force = std::clamp(a.force, 0.0f, 1.0f);
    Take take(soundSeconds(a.sound), sampleRate);
    const double pitch = a.pitch * (a.sound == Sound::Chime ? 1.0 : dice.around(1.0, 0.07));
    switch (a.sound) {
    case Sound::Step: step(take, dice, a, pitch); break;
    case Sound::Thud: thud(take, dice, a, pitch); break;
    case Sound::Rustle: rustle(take, dice, a, pitch); break;
    case Sound::Splash: splash(take, dice, a, pitch); break;
    case Sound::Chime: chime(take, dice, a, pitch); break;
    }
    return take.done();
}

} // namespace avgen::contact
