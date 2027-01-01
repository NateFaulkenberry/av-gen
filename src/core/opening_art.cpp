#include "core/opening_art.hpp"

#include "core/logo.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>

namespace avgen::core {

namespace {

constexpr double kStart = 0.4;    // black before it
constexpr double kReveal = 1.25;  // the light's way across the letters
constexpr double kSettled = 2.4;  // the sweep of colour has come to rest
constexpr double kApproved = 3.2; // the moment whose colours are exactly the logo's own
constexpr double kLoop = 8.0;
constexpr double kRing = logo::kStops.back().at;
constexpr double kOutlinesFrom = 1.25;
constexpr double kOutlinesTake = 1.1;
constexpr logo::Cells kCells = logo::lettering();

double smooth(double a) {
    a = std::clamp(a, 0.0, 1.0);
    return a * a * (3.0 - 2.0 * a);
}

// Where the 8 s loop stands, 0..1.
double loopAt(double seconds) {
    const double turns = (seconds - kApproved) / kLoop;
    return turns - std::floor(turns);
}

bool cell(int x, int y) {
    return x >= 0 && x < logo::kColumns && y >= 0 && y < logo::kRows &&
           kCells[static_cast<std::size_t>(x)][static_cast<std::size_t>(y)];
}

// A colour at `k` of 256.
std::uint32_t scaled(std::uint32_t c, unsigned k) {
    return ((((c & 0xff00ffu) * k) >> 8) & 0xff00ffu) | ((((c >> 8) & 0xffu) * k >> 8) << 8) | 0xff000000u;
}

std::size_t at(int y, int stride, int x = 0) {
    return static_cast<std::size_t>(y) * static_cast<std::size_t>(stride) + static_cast<std::size_t>(x);
}

} // namespace

double openingLogoKeep(double seconds) { return 1.0 - smooth(seconds / kOpeningLogoOut); }

double openingSceneShown(double seconds) {
    const double a = std::clamp(seconds / kOpeningSceneIn, 0.0, 1.0);
    return a * a * a * (a * (6.0 * a - 15.0) + 10.0);
}

OpeningArt::OpeningArt(int width, int height) {
    width = std::max(width, 2);
    height = std::max(height, 2);
    // At least one pixel a block; a picture smaller than the logo (no screen is) shows none of it.
    block_ = std::max(1, std::min(width / 80, height / 45));
    line_ = std::max(1, static_cast<int>(std::lround(block_ / 6.0)));
    pad_ = 2 * block_;
    baseline_ = static_cast<int>(logo::kBaseline * block_) / 2 * 2;
    const int lettering = logo::kColumns * block_;
    const int reach = static_cast<int>(std::lround(logo::kOutlines[0].x * block_)); // the outlines hang to the right
    box_.width = lettering + 2 * pad_;
    box_.height = baseline_ + pad_ + block_;
    box_.x = (width - lettering - reach) / 4 * 2 - pad_;
    box_.y = (height - baseline_) / 4 * 2 - pad_;
    if (box_.x < 0 || box_.y < 0 || box_.x + box_.width > width || box_.y + box_.height > height) {
        box_ = {};
        return;
    }
    edges_.assign(at(box_.height, box_.width), 0);
    outlines_ = edges_;
    strip_.resize(static_cast<std::size_t>(box_.width + box_.height));
    const auto fill = [&](int left, int top, int right, int bottom) {
        for (int y = top; y < bottom; ++y) {
            std::memset(&edges_[at(y, box_.width, left)], 255, static_cast<std::size_t>(right - left));
        }
    };
    const int before = line_ / 2;
    const int after = line_ - before;
    for (int y = 0; y < logo::kRows; ++y) {
        for (int x = 0; x < logo::kColumns; ++x) {
            if (!cell(x, y)) {
                continue;
            }
            const int l = pad_ + x * block_, t = pad_ + y * block_, r = l + block_, b = t + block_;
            if (!cell(x, y - 1)) fill(l - before, t - before, r + after, t + after);
            if (!cell(x, y + 1)) fill(l - before, b - before, r + after, b + after);
            if (!cell(x - 1, y)) fill(l - before, t - before, l + after, b + after);
            if (!cell(x + 1, y)) fill(r - before, t - before, r + after, b + after);
        }
    }
}

void OpeningArt::draw(double seconds, double keep, std::uint32_t* out, int stride) {
    for (int y = 0; y < box_.height; ++y) {
        std::fill_n(out + at(y, stride), box_.width, 0xff000000u);
    }
    if (seconds <= kStart || keep <= 0.0 || box_.width == 0) {
        return;
    }
    // This moment's colours. The name arrives in its own, then one sweep, then the ring turns for as long as it lasts.
    const double loop = loopAt(seconds);
    const double shift = loop * kRing - 0.975 * (1.0 - smooth((seconds - kStart) / (kSettled - kStart)));
    const double length = (460.0 * 460.0 + 60.0 * 60.0) / 460.0 * block_ / 10.0; // pixels along a row for 0..1
    std::size_t k = 0;
    for (std::size_t i = 0; i < strip_.size(); ++i) {
        double s = (static_cast<double>(i) + 0.5 - pad_ + (0.5 - pad_) * 60.0 / 460.0) / length - shift;
        s -= std::floor(s / kRing) * kRing;
        while (k > 0 && s < logo::kStops[k].at) {
            --k;
        }
        while (k + 2 < logo::kStops.size() && s >= logo::kStops[k + 1].at) {
            ++k;
        }
        const logo::Stop& p = logo::kStops[k];
        const logo::Stop& q = logo::kStops[k + 1];
        const double f = (s - p.at) / (q.at - p.at);
        const auto part = [&](double a, double b) { return static_cast<std::uint32_t>(std::lround((a + (b - a) * f) * keep)); };
        strip_[i] = 0xff000000u | part(p.r, q.r) << 16 | part(p.g, q.g) << 8 | part(p.b, q.b);
    }
    drawOutlines(seconds, out, stride);
    drawLetters(seconds, keep, out, stride);
    drawBars(seconds, loop, out, stride);
}

// Two outlines slide out from behind the letters.
void OpeningArt::drawOutlines(double seconds, std::uint32_t* out, int stride) {
    const double slide = 1.0 - std::pow(1.0 - std::clamp((seconds - kOutlinesFrom) / kOutlinesTake, 0.0, 1.0), 5);
    if (slide <= 0.0) {
        return;
    }
    const int first = pad_ - line_;
    const int right = pad_ + logo::kColumns * block_;
    if (outlinesAt_ != slide) {
        outlinesAt_ = slide;
        std::fill(outlines_.begin(), outlines_.end(), std::uint8_t{0});
        for (const logo::Offset& offset : logo::kOutlines) {
            // At rest an even number of pixels; on the way, between pixels.
            const double dx = 2.0 * static_cast<double>(std::lround(offset.x * block_ / 2.0)) * slide;
            const double dy = 2.0 * static_cast<double>(std::lround(offset.y * block_ / 2.0)) * slide;
            const int ix = static_cast<int>(dx), iy = static_cast<int>(dy);
            const int fx = static_cast<int>((dx - ix) * 256.0), fy = static_cast<int>((dy - iy) * 256.0);
            const int bottom = std::min(pad_ + logo::kRows * block_ + line_ + 1, box_.height - iy);
            for (int y = first; y < bottom; ++y) {
                const std::uint8_t* here = &edges_[at(y, box_.width)];
                const std::uint8_t* above = here - box_.width;
                std::uint8_t* to = &outlines_[at(y + iy, box_.width, ix)];
                const int end = std::min(right + line_ + 1, box_.width - ix);
                for (int x = first; x < end; ++x) {
                    const int v = ((here[x] * (256 - fx) + here[x - 1] * fx) * (256 - fy) +
                                   (above[x] * (256 - fx) + above[x - 1] * fx) * fy) >> 16;
                    to[x] = static_cast<std::uint8_t>(std::max<int>(to[x], v));
                }
            }
        }
    }
    const auto alpha = static_cast<unsigned>(logo::kOutlineAlpha * 257.0 * smooth((seconds - kOutlinesFrom) / 0.5));
    for (int y = first; y < std::min(box_.height, pad_ + (logo::kRows + 2) * block_); ++y) {
        const std::uint8_t* cover = &outlines_[at(y, box_.width)];
        const std::uint32_t* colour = colours(y);
        std::uint32_t* to = out + at(y, stride);
        for (int x = first; x < box_.width; ++x) {
            if (cover[x] != 0) {
                to[x] = scaled(colour[x], cover[x] * alpha >> 8);
            }
        }
    }
}

// The letters light up block by block, whitest where the light is.
void OpeningArt::drawLetters(double seconds, double keep, std::uint32_t* out, int stride) const {
    const double f = (seconds - kStart) / kReveal;
    const double front = f < 1.0 ? -3.0 + (logo::kColumns + 12) * (0.35 * f + 0.65 * smooth(f)) : 1e3;
    for (int cy = 0; cy < logo::kRows; ++cy) {
        for (int cx = 0; cx < logo::kColumns; ++cx) {
            const double behind = front - (cx + cy * 0.35);
            const double lit = smooth(behind / 5.0);
            if (lit <= 0.0 || !cell(cx, cy)) {
                continue;
            }
            const double hot = f < 1.2 ? std::exp(-(behind - 3.0) * (behind - 3.0) / 10.24) * 0.6 : 0.0;
            const int left = pad_ + cx * block_;
            for (int y = pad_ + cy * block_; y < pad_ + (cy + 1) * block_; ++y) {
                const std::uint32_t* colour = colours(y) + left;
                std::uint32_t* to = out + at(y, stride, left);
                if (lit >= 1.0 && hot < 0.002) {
                    std::copy_n(colour, block_, to);
                    continue;
                }
                for (int x = 0; x < block_; ++x) {
                    std::uint32_t pixel = 0xff000000u;
                    for (int shift = 0; shift < 24; shift += 8) {
                        const double own = colour[x] >> shift & 255u;
                        const double under = to[x] >> shift & 255u;
                        pixel |= static_cast<std::uint32_t>(
                                     std::lround(under * (1.0 - lit) + (own + (255.0 * keep - own) * hot) * lit))
                                 << shift;
                    }
                    to[x] = pixel;
                }
            }
        }
    }
}

// The bars rise behind the light and then keep swinging, each in its own whole number of swings a loop.
void OpeningArt::drawBars(double seconds, double loop, std::uint32_t* out, int stride) const {
    constexpr double kTurn = 2.0 * std::numbers::pi;
    const int inset = std::max(0, static_cast<int>(std::lround(block_ / 6.0)));
    const int wide = std::max(1, static_cast<int>(std::lround(block_ * 0.75)));
    const int foot = pad_ + baseline_;
    for (int i = 0; i < logo::kBars; ++i) {
        const double r = std::clamp((seconds - kStart - 0.35 - i * 0.8 / logo::kBars) / 0.9, 0.0, 1.0);
        const double rise = 1.0 - (1.0 - r) * (1.0 - r) * (1.0 - r);
        const double swing = 0.74 + 0.26 * std::sin(kTurn * (2 + i * 7 % 3) * loop + std::fmod(i * 2.399963, kTurn));
        const double tall = logo::barHeight(i) * block_ * rise * swing;
        if (tall <= 0.0) {
            continue;
        }
        const int whole = static_cast<int>(tall);
        const int left = pad_ + i * block_ + std::min(inset, block_ - wide);
        for (int y = foot - whole; y < foot; ++y) {
            std::copy_n(colours(y) + left, wide, out + at(y, stride, left));
        }
        const int top = foot - whole - 1; // the part of a pixel that is left
        for (int x = left; x < left + wide; ++x) {
            out[at(top, stride, x)] = scaled(colours(top)[x], static_cast<unsigned>((tall - whole) * 256.0));
        }
    }
}

} // namespace avgen::core
