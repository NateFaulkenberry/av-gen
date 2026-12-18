#include "ui/routes_list_logic.hpp"

#include "ui/route_row_logic.hpp"

#include <fmt/format.h>

#include <algorithm>

namespace avgen::ui {

std::vector<std::size_t> routesForPath(const std::vector<params::ModRoute>& routes, const std::string& path) {
    std::vector<std::size_t> out;
    for (std::size_t i = 0; i < routes.size(); ++i) {
        if (path.empty() || routes[i].target == path) {
            out.push_back(i);
        }
    }
    return out;
}

std::string routesFilterTitle(const std::string& path) { return path.empty() ? std::string{} : "Routes for " + path; }

std::string routesCountText(std::size_t shown, std::size_t total) {
    return fmt::format("{} of {} route{}", shown, total, total == 1 ? "" : "s");
}

std::string routeTitle(const params::ModRoute& route) { return route.source + " -> " + route.target; }

params::ModRoute twinOf(const params::ModRoute& route) {
    params::ModRoute twin = route;
    twin.fromGraph = false;
    twin.fromEntity = false;
    twin.fromMacro = false;
    twin.ownerEntity = params::ModRoute::kNoOwner;
    twin.planItem.clear();
    twin.spatialGain = 1.0f;
    twin.sourceId = signals::kInvalidSignal;
    twin.depthId = signals::kInvalidSignal;
    twin.depthMissing = false;
    twin.targetParam = nullptr;
    twin.lastOutput = 0.0f;
    twin.state = {};
    return twin;
}

bool TwoClickRemove::click(std::size_t index, std::uint64_t identity, double now) {
    if (armed_ && index_ == index && identity_ == identity && now - since_ <= kLifeSeconds) {
        armed_ = false;
        return true;
    }
    armed_ = true;
    index_ = index;
    identity_ = identity;
    since_ = now;
    return false;
}

bool TwoClickRemove::armedFor(std::size_t index, std::uint64_t identity) const {
    return armed_ && index_ == index && identity_ == identity;
}

void TwoClickRemove::tick(double now) {
    if (armed_ && now - since_ > kLifeSeconds) {
        armed_ = false;
    }
}

namespace {
bool sameRoutes(const std::vector<params::ModRoute>& a, const std::vector<params::ModRoute>& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (routeSignature(a[i]) != routeSignature(b[i])) {
            return false;
        }
    }
    return true;
}
} // namespace

void RouteEditRecorder::begin(const std::vector<params::ModRoute>& routes, bool pressed, bool held) {
    if (!changed_ && (pressed || (held && !baseline_))) {
        baseline_ = routes;
    }
}

std::optional<RouteEditRecorder::Edit> RouteEditRecorder::end(const std::vector<params::ModRoute>& routes, bool held) {
    if (!baseline_) {
        return std::nullopt;
    }
    if (!changed_ && !sameRoutes(*baseline_, routes)) {
        changed_ = true;
    }
    if (held) {
        return std::nullopt; // a drag still going, a text field still open
    }
    std::optional<Edit> out;
    if (changed_) {
        out = Edit{routeEditLabel(*baseline_, routes), std::move(*baseline_), routes};
    }
    reset();
    return out;
}

void RouteEditRecorder::reset() {
    baseline_.reset();
    changed_ = false;
}

std::string routeEditLabel(const std::vector<params::ModRoute>& before, const std::vector<params::ModRoute>& after) {
    if (before.size() == after.size()) {
        for (std::size_t i = 0; i < before.size(); ++i) {
            if (routeSignature(before[i]) != routeSignature(after[i])) {
                return "Edit route " + routeTitle(after[i]);
            }
        }
    }
    return "Edit routes";
}

EditCommand routeEditCommand(std::string label, std::vector<params::ModRoute> before,
                             std::vector<params::ModRoute> after, const params::Timeline& timeline) {
    EditCommand command(std::move(label));
    command.automation = std::make_unique<AutomationChange>();
    command.automation->before = timeline;
    command.automation->after = timeline;
    command.automation->routesTouched = true;
    command.automation->routesBefore = std::move(before);
    command.automation->routesAfter = std::move(after);
    return command;
}

} // namespace avgen::ui
