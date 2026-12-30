#include "api/light_repeats.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>

namespace avgen::api {

using nlohmann::json;

namespace {

constexpr double kLeastFps = 10.0;
constexpr double kRiseShare = 0.06;
constexpr double kLeastRise = 2.0;
constexpr double kTogetherSeconds = 0.1;

double tenth(double v) {
    return std::round(v * 10.0) / 10.0;
}

double middle(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v.empty() ? 0.0 : v[v.size() / 2];
}

} // namespace

std::vector<std::size_t> lightPeaks(std::span<const float> series, std::size_t stride, double fps) {
    std::vector<std::size_t> tops;
    const std::size_t n = stride == 0 ? 0 : (series.size() + stride - 1) / stride;
    if (n < 3 || !(fps > 0.0)) {
        return tops;
    }
    const auto at = [&](std::size_t i) { return static_cast<double>(series[i * stride]); };
    const auto reach = static_cast<std::size_t>(std::max(1.0, std::round(fps)));
    // The average over [i - reach, i + reach], as a running sum.
    double sum = 0.0;
    std::size_t from = 0;
    std::size_t to = 0;
    double low = at(0);
    double high = at(0);
    std::size_t top = 0;
    bool rising = false;
    for (std::size_t i = 0; i < n; ++i) {
        for (; to < std::min(n, i + reach + 1); ++to) {
            sum += at(to);
        }
        for (; from + reach < i; ++from) {
            sum -= at(from);
        }
        const double enough = std::max(kLeastRise, kRiseShare * sum / static_cast<double>(to - from));
        const double v = at(i);
        if (rising) {
            if (v > high) {
                high = v;
                top = i;
            } else if (high - v >= enough) {
                tops.push_back(top);
                rising = false;
                low = v;
            }
        } else if (v < low) {
            low = v;
        } else if (v - low >= enough) {
            rising = true;
            high = v;
            top = i;
        }
    }
    return tops;
}

json lightRepeatsJson(const LightGrid& grid, double startSeconds, double fps) {
    const std::size_t n = grid.frames();
    const std::size_t blocks = grid.blocks();
    if (!(fps >= kLeastFps)) {
        return nullptr;
    }
    const auto window = static_cast<std::size_t>(std::llround(kRepeatWindowSeconds * fps));
    const auto hop = std::max<std::size_t>(1, static_cast<std::size_t>(std::llround(0.5 * fps)));
    if (n < window) {
        return nullptr;
    }
    const auto enough = static_cast<std::size_t>(std::llround(kRepeatsPerSecond * kRepeatWindowSeconds));
    const std::size_t windows = (n - window) / hop + 1;
    std::vector<std::vector<double>> rates(windows); // of the blocks that count, per window
    const std::span<const float> all(grid.light);
    for (std::size_t b = 0; b < blocks; ++b) {
        const std::vector<std::size_t> tops = lightPeaks(all.subspan(b, n * blocks - b), blocks, fps);
        for (std::size_t w = 0; w < windows; ++w) {
            const auto first = std::lower_bound(tops.begin(), tops.end(), w * hop);
            const auto last = std::lower_bound(first, tops.end(), w * hop + window);
            const auto count = static_cast<std::size_t>(last - first);
            if (count >= enough) {
                rates[w].push_back(static_cast<double>(count) / kRepeatWindowSeconds);
            }
        }
    }
    const auto share = [&](std::size_t w) { return 100.0 * static_cast<double>(rates[w].size()) / static_cast<double>(blocks); };
    const auto second = [&](std::size_t frame) { return tenth(startSeconds + static_cast<double>(frame) / fps); };
    std::size_t worst = 0;
    json over = json::array();
    std::size_t end = 0; // of the stretch being joined, in frames
    for (std::size_t w = 0; w < windows; ++w) {
        // Of stretches with as much of the picture, the one that repeats fastest: the first is only partly in the flashing.
        if (rates[w].size() > rates[worst].size() || (rates[w].size() == rates[worst].size() && middle(rates[w]) > middle(rates[worst]))) {
            worst = w;
        }
        if (share(w) > kFlashingShare) {
            if (over.empty() || w * hop > end) {
                over.push_back(json{{"start", second(w * hop)}, {"end", 0.0}});
            }
            end = w * hop + window;
            over.back()["end"] = second(end);
        }
    }
    return json{{"share", tenth(share(worst))},
                {"perSecond", tenth(middle(rates[worst]))},
                {"start", second(worst * hop)},
                {"end", second(worst * hop + window)},
                {"over", std::move(over)},
                {"limit", kFlashingShare}};
}

bool lightFlashes(const json& lightRepeats) {
    return lightRepeats.is_object() && !lightRepeats.at("over").empty();
}

std::string lightRepeatsLine(const json& lightRepeats) {
    if (!lightRepeats.is_object()) {
        return {};
    }
    const double share = lightRepeats.at("share").get<double>();
    if (share <= 0.0) {
        return "no part of the picture brightens and dims twice a second";
    }
    std::string line = fmt::format("{}{:.0f}% of the picture brightens and dims {:.1f} times a second at {:.1f}-{:.1f} s",
                                   lightFlashes(lightRepeats) ? "FLASHING: " : "", share,
                                   lightRepeats.at("perSecond").get<double>(), lightRepeats.at("start").get<double>(),
                                   lightRepeats.at("end").get<double>());
    if (lightFlashes(lightRepeats)) {
        const json& over = lightRepeats.at("over");
        std::string where;
        for (std::size_t i = 0; i < std::min<std::size_t>(over.size(), 4); ++i) {
            where += fmt::format("{}{:.1f}-{:.1f} s", i == 0 ? "" : ", ", over[i].at("start").get<double>(), over[i].at("end").get<double>());
        }
        line += fmt::format(" (above the limit of {:.0f}% at {}{})", kFlashingShare, where, over.size() > 4 ? " and more" : "");
    }
    return line;
}

json lightInTurnJson(const std::vector<LightArea>& areas, double fps) {
    if (areas.size() < 2 || !(fps >= kLeastFps)) {
        return nullptr;
    }
    std::vector<std::vector<std::size_t>> tops;
    json list = json::array();
    for (const LightArea& a : areas) {
        tops.push_back(lightPeaks(a.light, 1, fps));
        const double seconds = static_cast<double>(a.light.size()) / fps;
        list.push_back(json{{"name", a.name},
                            {"peaks", tops.back().size()},
                            {"perSecond", seconds > 0.0 ? std::round(100.0 * static_cast<double>(tops.back().size()) / seconds) / 100.0 : 0.0}});
    }
    json out{{"areas", std::move(list)}, {"runs", 0}, {"inTurn", nullptr}, {"together", nullptr}, {"travelSeconds", nullptr}};
    for (std::size_t k = 0; k < tops.size(); ++k) {
        if (tops[k].empty()) {
            out["verdict"] = "too little to say";
            out["says"] = fmt::format("\"{}\" never brightens and dims in this stretch", areas[k].name);
            return out;
        }
    }
    std::size_t runs = 0;
    std::size_t complete = 0;
    std::vector<double> travel;
    for (std::size_t i = 0; i < tops[0].size(); ++i) {
        const bool last = i + 1 == tops[0].size();
        const std::size_t next = last ? areas[0].light.size() : tops[0][i + 1];
        std::size_t at = tops[0][i];
        bool whole = true;
        for (std::size_t k = 1; k < tops.size() && whole; ++k) {
            const auto after = std::upper_bound(tops[k].begin(), tops[k].end(), at);
            whole = after != tops[k].end() && *after < next;
            at = whole ? *after : at;
        }
        if (!whole && last) {
            continue; // the film ended first
        }
        ++runs;
        if (whole) {
            ++complete;
            travel.push_back(static_cast<double>(at - tops[0][i]) / fps);
        }
    }
    const double near = kTogetherSeconds * fps + 1e-6;
    double together = 0.0;
    for (std::size_t k = 0; k + 1 < tops.size(); ++k) {
        std::size_t hit = 0;
        for (const std::size_t t : tops[k]) {
            hit += std::ranges::any_of(tops[k + 1], [&](std::size_t o) {
                return std::abs(static_cast<double>(o) - static_cast<double>(t)) <= near;
            }) ? 1 : 0;
        }
        together += 100.0 * static_cast<double>(hit) / static_cast<double>(tops[k].size()) / static_cast<double>(tops.size() - 1);
    }
    const double inTurn = runs == 0 ? 0.0 : 100.0 * static_cast<double>(complete) / static_cast<double>(runs);
    out["runs"] = runs;
    out["together"] = std::round(together);
    if (runs > 0) {
        out["inTurn"] = std::round(inTurn);
    }
    if (!travel.empty()) {
        out["travelSeconds"] = std::round(middle(travel) * 100.0) / 100.0;
    }
    if (together > 50.0) {
        out["verdict"] = "together";
        out["says"] = fmt::format("the areas light up together, not one after another: {:.0f}% of the peaks have one in the next "
                                  "area within a tenth of a second", together);
    } else if (runs == 0) {
        out["verdict"] = "too little to say";
        out["says"] = "no whole run from the first area to the last fits in this stretch";
    } else if (inTurn >= 60.0) {
        out["verdict"] = "in turn";
        out["says"] = fmt::format("the areas light up one after another in {} of {} runs, first to last in {:.2f} s", complete, runs,
                                  middle(travel));
    } else {
        out["verdict"] = "no clear order";
        out["says"] = fmt::format("the areas light up one after another in only {} of {} runs: the first lights again before the "
                                  "last has, or the order differs", complete, runs);
    }
    return out;
}

} // namespace avgen::api
