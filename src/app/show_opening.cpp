#include "app/show_opening.hpp"

#include "core/opening_art.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <limits>
#include <utility>

namespace avgen::app {

namespace {
constexpr double kNever = std::numeric_limits<double>::infinity();
// Pictures are drawn a little before they are seen: the logo's going is decided that much ahead.
constexpr double kLead = 0.05;
// Time alone does not say a wait is stuck: one long frame is not.
constexpr int kLimitFrames = 10;
} // namespace

void ShowOpening::begin(const Facts& facts, bool logo) {
    *this = ShowOpening{};
    phase_ = Phase::Preparing;
    logo_ = logo;
    beganAt_ = facts.now;
    logoGoesAt_ = sceneComesAt_ = kNever;
    endedAtStart_ = facts.ended;
    last_ = facts;
    changedAt_ = facts.now;
}

void ShowOpening::stop() { *this = ShowOpening{}; }

bool ShowOpening::takeSceneStarts() { return std::exchange(sceneStarts_, false); }

void ShowOpening::decide(double now) {
    logoGoesAt_ = now + kLead;
    sceneComesAt_ = logoGoesAt_ + (logo_ ? core::kOpeningSceneAfter : 0.0);
    phase_ = Phase::Arriving;
}

void ShowOpening::update(const Facts& facts) {
    if (phase_ == Phase::None && !early_) {
        return;
    }
    const std::uint64_t building = facts.begun > facts.ended ? facts.begun - facts.ended : 0;
    const std::uint64_t missing = std::max(facts.missing, building);
    if (facts.begun != last_.begun || facts.ended != last_.ended) {
        changedAt_ = facts.now;
        framesSince_ = 0;
        even_ = SteadyStateDetector{20, 0.05, 2, 40};
    } else {
        ++framesSince_;
        if (missing == 0) {
            even_.note(std::max(facts.frameMs, kEasyFrameMs));
        }
    }
    last_ = facts;
    last_.missing = missing;
    done_ = facts.ended - endedAtStart_;
    total_ = std::max(total_, done_ + missing);

    const bool built = missing == 0 && framesSince_ >= kQuietFrames;
    const bool ready = built && even_.steady();
    if (phase_ == Phase::Preparing) {
        if (facts.now < beganAt_ + (logo_ ? core::kOpeningLogoSeconds - kLead : 0.0)) {
            return;
        }
        const double since = facts.now - changedAt_;
        const double limit = missing == 0 ? kUnevenLimit : building == 0 ? kIdleLimit : kOneBuildLimit;
        early_ = !ready && framesSince_ >= kLimitFrames && since > limit;
        early_ = early_ || (!ready && facts.now - beganAt_ > kWholeLimit);
        if (ready || early_) {
            decide(facts.now);
        }
        return;
    }
    if (ready) {
        early_ = false;
    }
    if (phase_ == Phase::Arriving && facts.now >= sceneComesAt_) {
        sceneStarts_ = sceneStarts_ || !std::exchange(sceneCame_, true);
        if (facts.now >= sceneComesAt_ + core::kOpeningSceneIn) {
            phase_ = Phase::None;
        }
    }
}

ShowOpening::View ShowOpening::view() const {
    View v;
    v.done = static_cast<int>(done_);
    v.total = static_cast<int>(total_);
    if (phase_ == Phase::Preparing) {
        v.preparing = true;
        v.text = total_ > 0 ? fmt::format("Preparing, {} of {}", done_, total_) : std::string("Preparing");
    } else if (early_) {
        v.warning = true;
        v.text = last_.missing > 0 ? fmt::format("Started, {} not loaded yet", last_.missing)
                                   : std::string("Started, not running evenly yet");
    }
    return v;
}

} // namespace avgen::app
