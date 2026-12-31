#include "ui/studio/perform_rides.hpp"

#include "ui/studio/store.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>

namespace avgen::ui::studio {

bool performerControlInProject(PerformerControl id) { return id != PerformerControl::Smoothing; }

void ShowRides::begin(const PerformerPort& port) {
    start_.clear();
    for (std::size_t i = 0; i < kPerformerControls; ++i) {
        const PerformerControl id = performerControlAt(i);
        if (!performerControlInProject(id)) {
            continue;
        }
        if (const auto v = port.read(id)) {
            start_.push_back({id, *v});
        }
    }
    project_.clear();
    for (params::PerformControl& c : port.projectControls()) {
        if (const auto v = port.readProject(c.parameter)) {
            project_.emplace_back(std::move(c), *v);
        }
    }
    active_ = true;
}

std::vector<RideChange> ShowRides::changes(const PerformerPort& port) const {
    std::vector<RideChange> out;
    for (const Remembered& r : start_) {
        const auto now = port.read(r.id);
        if (!now || std::abs(*now - r.value) <= kRideEpsilon) {
            continue;
        }
        const PerformerSpec& spec = performerSpec(r.id);
        RideChange c;
        c.id = r.id;
        c.before = r.value;
        c.after = *now;
        c.label = spec.label;
        c.text = fmt::format("{}: {} to {}", spec.label, performerText(spec, r.value), performerText(spec, *now));
        out.push_back(std::move(c));
    }
    for (const auto& [control, before] : project_) {
        const auto now = port.readProject(control.parameter);
        if (now && std::abs(*now - before) > kRideEpsilon) {
            RideChange c;
            c.before = before;
            c.after = *now;
            c.label = control.label;
            c.text = fmt::format("{}: {} to {}", control.label, control.text(static_cast<float>(before)), control.text(static_cast<float>(*now)));
            out.push_back(std::move(c));
        }
    }
    return out;
}

void ShowRides::putBack(PerformerPort& port) const {
    for (const Remembered& r : start_) {
        (void)port.write(r.id, r.value);
    }
    for (const auto& [control, value] : project_) {
        (void)port.writeProject(control.parameter, value);
    }
}

void ShowRides::end() {
    start_.clear();
    project_.clear();
    active_ = false;
}

RideQuestion rideQuestion(const std::vector<RideChange>& changes) {
    RideQuestion q;
    if (changes.empty()) {
        return q;
    }
    q.title = "Keep the values the show ended on?";
    for (const RideChange& c : changes) {
        q.lines.push_back(c.text);
    }
    return q;
}

bool HeldChord::update(bool down, double dtSeconds) {
    if (!down) {
        held_ = 0.0;
        fired_ = false;
        return false;
    }
    if (fired_) {
        return false;
    }
    held_ += std::max(0.0, dtSeconds);
    if (held_ >= hold_) {
        fired_ = true;
        held_ = 0.0;
        return true;
    }
    return false;
}

double HeldChord::progress() const { return hold_ > 0.0 ? std::clamp(held_ / hold_, 0.0, 1.0) : 0.0; }

std::string performAgentLine(const AgentsSlice& agents) {
    for (const AgentTask& t : agents.tasks) {
        if (!t.finished && t.heldForShow) {
            return fmt::format("{}: held during the show", t.label);
        }
    }
    return {};
}

} // namespace avgen::ui::studio
