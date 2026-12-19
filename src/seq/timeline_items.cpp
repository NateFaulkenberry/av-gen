#include "seq/timeline_items.hpp"

#include <fmt/format.h>

#include <unordered_map>

namespace avgen::seq {

namespace {

std::string withComponent(std::string key, int component) {
    if (component >= 0) {
        key += fmt::format("#{}", component);
    }
    return key;
}

// `<key>~n` for the n-th use of a key (n >= 2).
std::vector<std::string> numbered(std::vector<std::string> keys) {
    std::unordered_map<std::string, int> seen;
    seen.reserve(keys.size());
    for (std::string& k : keys) {
        const int n = ++seen[k];
        if (n >= 2) {
            k += fmt::format("~{}", n);
        }
    }
    return keys;
}

std::string_view shortTarget(std::string_view target) {
    constexpr std::string_view kNodes = "nodes/";
    return target.starts_with(kNodes) ? target.substr(kNodes.size()) : target;
}

std::string componentSuffix(int component) {
    static constexpr std::string_view kAxes = "xyzw";
    if (component < 0) {
        return {};
    }
    if (component < static_cast<int>(kAxes.size())) {
        return std::string(".") + kAxes[static_cast<std::size_t>(component)];
    }
    return fmt::format(".{}", component);
}

} // namespace

std::vector<std::string> parameterKeys(std::span<const params::Track> tracks) {
    std::vector<std::string> keys;
    keys.reserve(tracks.size());
    for (const params::Track& t : tracks) {
        keys.push_back(withComponent(t.target, t.component));
    }
    return numbered(std::move(keys));
}

std::vector<std::string> parameterKeys(std::span<const params::Track> tracks, std::span<const std::size_t> at) {
    std::vector<std::string> keys;
    keys.reserve(at.size());
    for (const std::size_t i : at) {
        keys.push_back(i < tracks.size() ? withComponent(tracks[i].target, tracks[i].component) : std::string{});
    }
    return numbered(std::move(keys));
}

std::vector<std::string> routeKeys(std::span<const RouteInfo> routes) {
    std::vector<std::string> keys;
    keys.reserve(routes.size());
    for (const RouteInfo& r : routes) {
        keys.push_back(withComponent(r.source + ">" + r.target, r.component));
    }
    return numbered(std::move(keys));
}

std::string parameterLabel(const params::Track& track) {
    return std::string(shortTarget(track.target)) + componentSuffix(track.component);
}

std::string routeLabel(const RouteInfo& route) {
    return fmt::format("{} -> {}{}", route.source, shortTarget(route.target), componentSuffix(route.component));
}

std::vector<ActivitySpan> routeActivity(const RouteInfo& route, double endOfPiece) {
    if (!route.enabled || endOfPiece <= 0.0) {
        return {};
    }
    return {ActivitySpan{0.0, endOfPiece}};
}

} // namespace avgen::seq
