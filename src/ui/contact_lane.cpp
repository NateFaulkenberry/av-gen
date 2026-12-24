#include "ui/contact_lane.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>

namespace avgen::ui {

namespace {

std::string words(std::string text) {
    std::replace(text.begin(), text.end(), '_', ' ');
    return text;
}

} // namespace

bool ContactLane::refresh(std::shared_ptr<const app::ContactScan> scan) {
    if (scan == scan_) {
        return false;
    }
    scan_ = std::move(scan);
    marks_.clear();
    if (scan_ != nullptr) {
        const auto& records = scan_->log.records();
        marks_.reserve(records.size());
        for (std::size_t i = 0; i < records.size(); ++i) {
            const contact::Record& r = records[i];
            marks_.push_back({r.begin, r.open() ? scan_->seconds : r.end, r.kind, r.state != contact::State::Touched,
                              static_cast<std::uint32_t>(i)});
        }
        // A record is written on the step it is noticed and begins between that step and the one before.
        std::stable_sort(marks_.begin(), marks_.end(), [](const ContactMark& a, const ContactMark& b) { return a.begin < b.begin; });
    }
    return true;
}

std::pair<std::size_t, std::size_t> ContactLane::between(double from, double to) const {
    const auto before = [](const ContactMark& m, double t) { return m.begin < t; };
    const auto first = std::lower_bound(marks_.begin(), marks_.end(), from, before);
    const auto last = std::lower_bound(first, marks_.end(), to, before);
    return {static_cast<std::size_t>(first - marks_.begin()), static_cast<std::size_t>(last - marks_.begin())};
}

std::optional<std::size_t> ContactLane::nearest(double at, double reach) const {
    const auto [first, last] = between(at - reach, at + reach);
    std::optional<std::size_t> best;
    for (std::size_t i = first; i < last; ++i) {
        if (!best || std::abs(marks_[i].begin - at) < std::abs(marks_[*best].begin - at)) {
            best = i;
        }
    }
    return best;
}

std::string ContactLane::label(std::size_t mark) const {
    const contact::Record& r = scan_->log.records()[marks_[mark].record];
    const std::string& who = scan_->log.name(r.entity);
    const std::string part = words(scan_->log.name(r.part));
    const std::string& surface = scan_->log.name(r.surface);
    const std::string& other = scan_->log.name(r.other);
    std::string what;
    if (r.kind == contact::Kind::Body) {
        what = fmt::format("{} against {}", who, other);
    } else if (r.kind == contact::Kind::Landing || r.kind == contact::Kind::Object) {
        what = fmt::format("{} on {}", who, surface);
    } else if (marks_[mark].missed) {
        what = surface.empty() ? fmt::format("{}, {} over nothing", who, part)
                               : fmt::format("{}, {} {:.1f} cm above {}", who, part, static_cast<double>(r.gap) * 100.0, surface);
    } else {
        what = fmt::format("{}, {} on {}", who, part, surface);
    }
    return fmt::format("{}, {:.2f} s", what, r.begin);
}

} // namespace avgen::ui
