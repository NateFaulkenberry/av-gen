#include "gpu/slice_plan.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace avgen::gpu {

bool ChangeWatch::note(const Seen& now, double seconds, Place place) {
    if (!last_) {
        last_ = now; // the first frame: nothing was measured before it
        return false;
    }
    edited_ = edited_ || now.edits != last_->edits;
    viewChanged_ = viewChanged_ || now.world != last_->world || now.cut != last_->cut;
    last_ = now;
    if (place == Place::Show) {
        viewChanged_ = false;
    }
    if ((!edited_ && !viewChanged_) || (place != Place::Render && seconds - noticedAt_ < kAgainSeconds)) {
        return false;
    }
    edited_ = false;
    viewChanged_ = false;
    noticedAt_ = seconds;
    return true;
}

namespace {

std::size_t sizeClass(double pixels) {
    return static_cast<std::size_t>(std::clamp(std::log2(std::max(pixels, 1.0)), 0.0, static_cast<double>(SliceBook::kSizes - 1)));
}

double scaled(const SliceBook::Cost& c, double pixels) { return c.ms * pixels / c.pixels; }

} // namespace

const SliceBook::Cost* SliceBook::find(std::string_view label, double pixels) const {
    const auto it = costs_.find(label);
    if (it == costs_.end()) {
        return nullptr;
    }
    const Sizes& sizes = it->second;
    const std::size_t own = sizeClass(pixels);
    if (sizes[own].pixels > 0.0) {
        return &sizes[own];
    }
    // Never drawn near this size: the next size measured on either side, whichever makes it dearer.
    const Cost* found = nullptr;
    for (std::size_t i = own; i-- > 0;) {
        if (sizes[i].pixels > 0.0) {
            found = &sizes[i];
            break;
        }
    }
    for (std::size_t i = own + 1; i < sizes.size(); ++i) {
        if (sizes[i].pixels > 0.0) {
            return found == nullptr || scaled(sizes[i], pixels) > scaled(*found, pixels) ? &sizes[i] : found;
        }
    }
    return found;
}

bool SliceBook::measured(std::string_view label, double pixels) const {
    const auto it = costs_.find(label);
    return it != costs_.end() && it->second[sizeClass(pixels)].pixels > 0.0;
}

bool SliceBook::doubted(std::string_view label, double pixels, RowCost cost) const {
    const Cost* c = find(label, pixels);
    return c != nullptr && c->measuredAt < changes_ && (cost == RowCost::March || scaled(*c, pixels) > kDoubtAboveMs);
}

std::optional<double> SliceBook::predict(std::string_view label, double pixels) const {
    const Cost* c = find(label, pixels);
    return c == nullptr ? std::nullopt : std::optional<double>(scaled(*c, pixels));
}

double SliceBook::peakRowMs(std::string_view label, std::uint32_t width, std::uint32_t height) const {
    const Cost* c = find(label, static_cast<double>(width) * height);
    return c == nullptr || c->peakWidth <= 0.0 ? 0.0 : c->peakRowMs * width / c->peakWidth;
}

SliceBook::How SliceBook::decide(std::string_view label, std::uint32_t width, std::uint32_t height,
                                 const SliceTuning& t, RowCost cost) const {
    if (height < 2 * t.minRows) {
        return How::Whole;
    }
    const double pixels = static_cast<double>(width) * height;
    const std::optional<double> ms = predict(label, pixels);
    if (!ms) {
        return pixels > t.probePixels ? How::Probe : How::Whole;
    }
    if (doubted(label, pixels, cost)) {
        return How::Probe; // a small one too: a march in few pixels can be as heavy as any
    }
    if (*ms > t.sliceAboveMs) {
        return How::Bands;
    }
    const bool trusted = measured(label, pixels) || *ms < t.trustNewSize * t.sliceAboveMs;
    return trusted || pixels <= t.probePixels ? How::Whole : How::Probe;
}

void SliceBook::learnWhole(std::string_view label, double pixels, double ms, std::uint32_t drawnAt) {
    if (pixels <= 0.0 || !(ms > 0.0)) {
        return; // 0 is a stamp the driver did not write, not a pass that took no time
    }
    auto it = costs_.find(label);
    if (it == costs_.end()) {
        it = costs_.emplace(std::string(label), Sizes{}).first;
    }
    Cost& c = it->second[sizeClass(pixels)];
    drawnAt = std::min(drawnAt, changes_);
    if (drawnAt < c.measuredAt) {
        return;
    }
    c.measuredAt = drawnAt;
    const double predicted = c.pixels > 0.0 ? scaled(c, pixels) : 0.0;
    c.ms = ms >= predicted ? ms : 0.7 * predicted + 0.3 * ms;
    c.pixels = pixels;
}

void SliceBook::learnBands(std::string_view label, double pixels, double ms, double peakRowMs, double width) {
    if (pixels <= 0.0) {
        return;
    }
    Cost& c = costs_[std::string(label)][sizeClass(pixels)];
    c.ms = ms;
    c.pixels = pixels;
    c.peakRowMs = peakRowMs;
    c.peakWidth = width;
    c.measuredAt = changes_;
}

namespace {

std::string forgivenKey(std::string_view label, double pixels) {
    return std::string(label) + '#' + std::to_string(sizeClass(pixels));
}

} // namespace

BandWalk SliceBook::walk(std::string_view label, std::uint32_t width, std::uint32_t height, const SliceTuning& t,
                         RowCost cost, bool probe) const {
    const bool mayForgive = !forgiven_.contains(forgivenKey(label, static_cast<double>(width) * height));
    return {height, probe ? 0.0 : peakRowMs(label, width, height), t, cost, mayForgive};
}

void SliceBook::forgive(std::string_view label, double pixels) { forgiven_.insert(forgivenKey(label, pixels)); }

BandWalk::BandWalk(std::uint32_t height, double rowMs, const SliceTuning& tuning, RowCost cost, bool mayForgive)
    : tuning_(tuning), height_(height), knownRowMs_(std::max(rowMs, 0.0)), unmeasured_(!(rowMs > 0.0)), cost_(cost),
      mayForgive_(mayForgive) {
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
    std::uint32_t end = std::min(height_, next_ + (afterSlow_ ? tuning_.minRows : rows_));
    if (!afterSlow_ && height_ - end < tuning_.minRows) {
        end = height_; // no sliver at the bottom
    }
    return {next_, end};
}

void BandWalk::done(double ms) {
    const Band b = next();
    const std::uint32_t rows = b.end - b.begin;
    next_ = b.end;
    // One small band past the limit is not believed: a shader still being compiled at its first draw, or another
    // program on the GPU, takes that long once. Nothing is learnt from it; a second is the pass. No band is under
    // `minRows`, so the one after it is that, without the rows a last band would take in.
    const bool slow = rows < 2 * tuning_.minRows && ms > tuning_.refuseAboveMs;
    afterSlow_ = slow && mayForgive_ && !forgave_;
    if (afterSlow_) {
        forgave_ = true;
        return;
    }
    ++bands_;
    totalMs_ += ms;
    longestMs_ = std::max(longestMs_, ms);
    minMs_ = bands_ == 1 ? ms : std::min(minMs_, ms);
    if (slow) {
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
    if (bands_ == 0 || finished() || forgave_) {
        return false;
    }
    const auto left = static_cast<double>(height_ - next_);
    if (unmeasured_ && cost_ != RowCost::Even && left > unseenRows()) {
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

void MeasureBudget::beginFrame() {
    spentMs_ = 0.0;
    resumed_ = false;
    paused_ = false;
}

BandWalk MeasureBudget::walk(std::string_view label, std::uint32_t width, std::uint32_t height, std::uint32_t changes,
                             BandWalk fresh) {
    resumed_ = false;
    if (!left_) {
        return fresh;
    }
    const std::optional<Left> left = std::exchange(left_, std::nullopt);
    if (left->label != label || left->width != width || left->height != height || left->changes != changes) {
        return fresh; // the frame is another one: what was seen of the pass is not this pass
    }
    resumed_ = true;
    return left->walk;
}

bool MeasureBudget::stopsAfter(double ms, std::string_view label, std::uint32_t width, std::uint32_t height,
                               std::uint32_t changes, const BandWalk& walk) {
    spentMs_ += ms;
    if (budgetMs_ <= 0.0 || spentMs_ < budgetMs_ || walk.finished() || walk.restIsCheap()) {
        return false;
    }
    left_ = Left{std::string(label), width, height, changes, walk};
    paused_ = true;
    return true;
}

void MeasureBudget::measured() {
    paused_ = resumed_ || (budgetMs_ > 0.0 && spentMs_ >= budgetMs_);
    resumed_ = false;
}

} // namespace avgen::gpu
