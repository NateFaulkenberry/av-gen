#include "ui/edit/transport_logic.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>

namespace avgen::ui::edit {

std::string clockText(double seconds) {
    if (!(seconds > 0.0)) {
        seconds = 0.0;
    }
    const auto hundredths = static_cast<long long>(std::floor(seconds * 100.0 + 0.5));
    const long long whole = hundredths / 100;
    const long long frac = hundredths % 100;
    const long long h = whole / 3600;
    const long long m = (whole / 60) % 60;
    const long long s = whole % 60;
    if (h > 0) {
        return fmt::format("{}:{:02}:{:02}.{:02}", h, m, s, frac);
    }
    return fmt::format("{}:{:02}.{:02}", m + h * 60, s, frac);
}

std::string positionText(const TransportFacts& facts) {
    if (facts.duration > 0.0) {
        return clockText(facts.position) + " / " + clockText(facts.duration);
    }
    return clockText(facts.position);
}

double scrubSeconds(double fraction, double duration) {
    if (!(duration > 0.0)) {
        return 0.0;
    }
    return std::clamp(fraction, 0.0, 1.0) * duration;
}

double scrubFraction(double position, double duration) {
    if (!(duration > 0.0)) {
        return 0.0;
    }
    return std::clamp(position / duration, 0.0, 1.0);
}

double stepTarget(double position, int frames, double fps, double duration) {
    const double step = fps > 0.0 ? static_cast<double>(frames) / fps : 0.0;
    double target = std::max(0.0, position + step);
    if (duration > 0.0) {
        target = std::min(target, duration);
    }
    return target;
}

std::string rateLabel(double rate) {
    if (std::abs(rate - std::round(rate)) < 1e-9) {
        return fmt::format("{}x", static_cast<long long>(std::llround(rate)));
    }
    std::string text = fmt::format("{:.2f}", rate);
    while (!text.empty() && text.back() == '0') {
        text.pop_back();
    }
    return text + "x";
}

} // namespace avgen::ui::edit
