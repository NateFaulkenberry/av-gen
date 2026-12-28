#include "gpu/slice_plan.hpp"

#include <algorithm>
#include <cmath>

namespace avgen::gpu {

const SliceBook::Cost* SliceBook::find(std::string_view label) const {
    const auto it = costs_.find(label);
    return it == costs_.end() ? nullptr : &it->second;
}

std::optional<double> SliceBook::predict(std::string_view label, double pixels) const {
    const Cost* c = find(label);
    if (c == nullptr || c->pixels <= 0.0) {
        return std::nullopt;
    }
    return c->ms * pixels / c->pixels;
}

double SliceBook::peakRowMs(std::string_view label, double width) const {
    const Cost* c = find(label);
    return c == nullptr || c->peakWidth <= 0.0 ? 0.0 : c->peakRowMs * width / c->peakWidth;
}

SliceBook::How SliceBook::decide(std::string_view label, std::uint32_t width, std::uint32_t height,
                                 const SliceTuning& t) const {
    if (height < 2 * t.minRows) {
        return How::Whole;
    }
    const double pixels = static_cast<double>(width) * height;
    const std::optional<double> ms = predict(label, pixels);
    if (!ms) {
        return pixels > t.probePixels ? How::Probe : How::Whole;
    }
    return *ms > t.sliceAboveMs ? How::Bands : How::Whole;
}

void SliceBook::learnWhole(std::string_view label, double pixels, double ms) {
    if (pixels <= 0.0 || !(ms >= 0.0)) {
        return;
    }
    auto it = costs_.find(label);
    if (it == costs_.end()) {
        costs_.emplace(std::string(label), Cost{ms, pixels, 0.0, 0.0});
        return;
    }
    Cost& c = it->second;
    // One label may name passes of several sizes (a blur's levels). The largest speaks for them; a smaller one only
    // when it costs more than the prediction for its size.
    const double predicted = c.pixels > 0.0 ? c.ms * pixels / c.pixels : 0.0;
    if (pixels < 0.9 * c.pixels && ms <= predicted) {
        return;
    }
    c.ms = ms >= predicted ? ms : 0.7 * predicted + 0.3 * ms;
    c.pixels = pixels;
}

void SliceBook::learnBands(std::string_view label, double pixels, double ms, double peakRowMs, double width) {
    if (pixels <= 0.0) {
        return;
    }
    Cost& c = costs_[std::string(label)];
    c.ms = ms;
    c.pixels = pixels;
    c.peakRowMs = peakRowMs;
    c.peakWidth = width;
}

BandWalk::BandWalk(std::uint32_t height, double rowMs, const SliceTuning& tuning, RowCost cost)
    : tuning_(tuning), height_(height), knownRowMs_(std::max(rowMs, 0.0)), unmeasured_(!(rowMs > 0.0)), cost_(cost) {
    // Unmeasured: a 64th of the picture. A frame that would take 5 s whole starts with about 80 ms.
    rows_ = rowMs > 0.0 ? aligned(tuning_.targetMs / rowMs) : aligned(static_cast<double>(height) / 64.0);
}

std::uint32_t BandWalk::aligned(double rows) const {
    const double step = tuning_.minRows;
    const double r = std::clamp(std::floor(rows / step) * step, step, static_cast<double>(std::max(height_, 1u)) + step);
    return static_cast<std::uint32_t>(r);
}

double BandWalk::unseenRows() const { return std::max(static_cast<double>(height_) / 16.0, 2.0 * tuning_.minRows); }

double BandWalk::knownRowMs() const {
    // Where most of a band is the same whatever its rows (vertex work), the dearest row was measured with it inside.
    return fixedMs_ > 0.25 * tuning_.targetMs ? 0.0 : knownRowMs_;
}

BandWalk::Band BandWalk::next() const {
    std::uint32_t end = std::min(height_, next_ + rows_);
    if (height_ - end < tuning_.minRows) {
        end = height_; // no sliver at the bottom
    }
    return {next_, end};
}

void BandWalk::done(double ms) {
    const Band b = next();
    const std::uint32_t rows = b.end - b.begin;
    next_ = b.end;
    ++bands_;
    totalMs_ += ms;
    longestMs_ = std::max(longestMs_, ms);
    minMs_ = bands_ == 1 ? ms : std::min(minMs_, ms);
    if (rows < 2 * tuning_.minRows && ms > tuning_.refuseAboveMs) {
        stuck_ = true;
    }
    // Halving the rows did not bring the time down by a quarter, or doubling them did not bring it up by a third: most of
    // it is there whatever the rows, and smaller bands would only pay it more often.
    if (lastRows_ != 0 && ((rows * 2 <= lastRows_ && ms > 0.75 * lastMs_) || (rows >= 2 * lastRows_ && 0.75 * ms < lastMs_))) {
        fixedMs_ = std::max(fixedMs_, std::min(ms, lastMs_) * 0.75);
    }
    fixedMs_ = std::min(fixedMs_, minMs_);
    const double shared = std::max(fixedMs_, std::min(tuning_.waitMs, minMs_));
    rowMs_ = std::max(ms - shared, 0.01 * ms) / static_cast<double>(std::max(rows, 1u));
    peakRowMs_ = std::max(peakRowMs_, rowMs_);
    lastRows_ = rows;
    lastMs_ = ms;
    const double target = std::max(tuning_.targetMs, std::min(tuning_.fixedCapMs, 2.0 * fixedMs_));
    const double room = std::max(target - shared, 0.25 * target);
    // Never more than four times the last: the next rows may be far dearer than these.
    double want = std::min(rowMs_ > 0.0 ? room / rowMs_ : 4.0 * rows, 4.0 * rows);
    // The smallest band cannot be halved to tell its fixed part from its rows, so it is doubled, where twice the time is
    // still under the limit.
    if (rows <= tuning_.minRows && fixedMs_ <= 0.0 && 2.0 * ms <= tuning_.sliceAboveMs) {
        want = std::max(want, 2.0 * rows);
    }
    // A pass measured for the first time: a sixteenth of the picture at most, however cheap the rows so far.
    if (unmeasured_) {
        want = std::min(want, unseenRows());
    }
    // ADR-3367: rows that cost nothing do not make the next ones cheap. No band grows past what the dearest row known would
    // make too long.
    if (const double known = knownRowMs(); known > 0.0) {
        want = std::min(want, tuning_.sliceAboveMs / known);
    }
    rows_ = aligned(want);
}

bool BandWalk::restIsCheap() const {
    if (bands_ == 0 || finished()) {
        return false;
    }
    const auto left = static_cast<double>(height_ - next_);
    if (unmeasured_ && cost_ == RowCost::Uneven && left > unseenRows()) {
        return false; // ADR-3367: an empty sky says nothing about what stands under it
    }
    return std::max(4.0 * rowMs_, knownRowMs()) * left <= tuning_.sliceAboveMs;
}

double BandWalk::wholeMs() const {
    if (bands_ == 0) {
        return 0.0;
    }
    const double overhead = std::max(fixedMs_, std::min(minMs_, tuning_.waitMs));
    const double drawn = std::max(totalMs_ - overhead * static_cast<double>(bands_ - 1), longestMs_);
    return drawn + rowMs_ * static_cast<double>(height_ - next_);
}

} // namespace avgen::gpu
