#pragma once

// ADR-3445: how every sound level meter moves. Drawing only: what is measured, the signals and what agents read stay
// raw. Worked out from elapsed time, so it is the same at any frame rate. No ImGui.

#include <algorithm>
#include <cmath>

namespace avgen::ui::kit {

inline constexpr double kMeterRiseSeconds = 0.022;           // about 90% of a step in 50 ms
inline constexpr double kMeterFallDbPerSecond = 22.0;
inline constexpr double kMeterRangeDb = 60.0;                // a dB bar runs from -60 to 0
inline constexpr double kMeterFallPerSecond = kMeterFallDbPerSecond / kMeterRangeDb; // the same fall on a 0..1 bar
inline constexpr double kMeterPeakHoldSeconds = 0.8;
inline constexpr double kMeterNumberSeconds = 0.2;           // the number changes at most five times a second
inline constexpr float kMeterSilentDb = -120.0f;

// A quick rise toward `heard`, or a steady fall that never goes past it.
[[nodiscard]] inline double meterFollow(double shown, double heard, double dt, double fallPerSecond) {
    dt = std::max(dt, 0.0);
    if (heard >= shown) {
        const double next = shown + (heard - shown) * (1.0 - std::exp(-dt / kMeterRiseSeconds));
        return heard - next < 1e-3 ? heard : next;
    }
    return std::max(heard, shown - fallPerSecond * dt);
}

// A peak: up at once, held, then the same fall.
[[nodiscard]] inline double meterPeak(double shown, double heard, double dt, double fallPerSecond, double& holdLeft) {
    dt = std::max(dt, 0.0);
    if (heard >= shown) {
        holdLeft = kMeterPeakHoldSeconds;
        return heard;
    }
    if (holdLeft > 0.0) {
        holdLeft -= dt;
        return shown;
    }
    return std::max(heard, shown - fallPerSecond * dt);
}

// One meter's state: where the bar is, and the number beside it, which is refreshed less often.
struct Meter {
    double value = 0.0;
    double number = 0.0;
    double numberAge = -1.0; // negative: no number yet

    void step(double heard, double dt, double fallPerSecond) {
        value = meterFollow(value, heard, dt, fallPerSecond);
        if (numberAge < 0.0 || numberAge >= kMeterNumberSeconds - 1e-9) {
            number = value;
            numberAge = 0.0;
        }
        numberAge += std::max(dt, 0.0);
    }
    void reset(double to) { *this = Meter{to, to, -1.0}; }
};

// A meter in dB (the number is dB, the bar `dbBar(value)`).
[[nodiscard]] inline Meter silentMeter() { return Meter{kMeterSilentDb, kMeterSilentDb, -1.0}; }
inline void stepDb(Meter& m, float heardDb, double dt) {
    m.step(std::max(heardDb, kMeterSilentDb), dt, kMeterFallDbPerSecond);
}
[[nodiscard]] inline float dbBar(double db) {
    return static_cast<float>(std::clamp((db + kMeterRangeDb) / kMeterRangeDb, 0.0, 1.0));
}

} // namespace avgen::ui::kit
