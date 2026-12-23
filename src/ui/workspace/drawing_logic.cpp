#include "ui/workspace/drawing_logic.hpp"

#include <algorithm>
#include <cmath>

namespace avgen::ui::workspace {

namespace {

float dist(DrawPt a, DrawPt b) { return std::hypot(a.x - b.x, a.y - b.y); }

float distToSegment(DrawPt p, DrawPt a, DrawPt b) {
    const float dx = b.x - a.x;
    const float dy = b.y - a.y;
    const float len2 = dx * dx + dy * dy;
    if (len2 <= 1e-12f) {
        return dist(p, a);
    }
    const float t = std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / len2, 0.0f, 1.0f);
    return dist(p, DrawPt{a.x + dx * t, a.y + dy * t});
}

void rdp(const std::vector<DrawPt>& in, std::size_t lo, std::size_t hi, float tolerance, std::vector<bool>& keep) {
    if (hi <= lo + 1) {
        return;
    }
    float worst = 0.0f;
    std::size_t at = lo;
    for (std::size_t i = lo + 1; i < hi; ++i) {
        const float d = distToSegment(in[i], in[lo], in[hi]);
        if (d > worst) {
            worst = d;
            at = i;
        }
    }
    if (worst > tolerance) {
        keep[at] = true;
        rdp(in, lo, at, tolerance, keep);
        rdp(in, at, hi, tolerance, keep);
    }
}

} // namespace

std::vector<DrawPt> pointsOf(const StrokeData& stroke) {
    std::vector<DrawPt> out;
    for (std::size_t i = 0; i + 1 < stroke.points.size(); i += 2) {
        out.push_back(DrawPt{stroke.points[i], stroke.points[i + 1]});
    }
    return out;
}

std::vector<float> flatten(const std::vector<DrawPt>& points) {
    std::vector<float> out;
    out.reserve(points.size() * 2);
    for (const DrawPt& p : points) {
        out.push_back(p.x);
        out.push_back(p.y);
    }
    return out;
}

std::vector<DrawPt> tidyStroke(const std::vector<DrawPt>& raw, float minGap, float tolerance) {
    if (raw.size() <= 2) {
        return raw;
    }
    std::vector<DrawPt> spaced;
    spaced.push_back(raw.front());
    for (std::size_t i = 1; i + 1 < raw.size(); ++i) {
        if (dist(raw[i], spaced.back()) >= minGap) {
            spaced.push_back(raw[i]);
        }
    }
    if (dist(raw.back(), spaced.back()) > 0.0f || spaced.size() == 1) {
        spaced.push_back(raw.back());
    }
    std::vector<bool> keep(spaced.size(), false);
    keep.front() = true;
    keep.back() = true;
    rdp(spaced, 0, spaced.size() - 1, tolerance, keep);
    std::vector<DrawPt> out;
    for (std::size_t i = 0; i < spaced.size(); ++i) {
        if (keep[i]) {
            out.push_back(spaced[i]);
        }
    }
    return out;
}

std::vector<DrawPt> smoothPath(const std::vector<DrawPt>& points, int rounds) {
    std::vector<DrawPt> cur = points;
    for (int r = 0; r < rounds && cur.size() > 2; ++r) {
        std::vector<DrawPt> next;
        next.push_back(cur.front());
        for (std::size_t i = 0; i + 1 < cur.size(); ++i) {
            const DrawPt a = cur[i];
            const DrawPt b = cur[i + 1];
            next.push_back(DrawPt{a.x * 0.75f + b.x * 0.25f, a.y * 0.75f + b.y * 0.25f});
            next.push_back(DrawPt{a.x * 0.25f + b.x * 0.75f, a.y * 0.25f + b.y * 0.75f});
        }
        next.push_back(cur.back());
        cur = std::move(next);
    }
    return cur;
}

std::vector<std::vector<DrawPt>> strokePolylines(const StrokeData& stroke, DrawPt origin, DrawPt size, float headLength) {
    const std::vector<DrawPt> pts = pointsOf(stroke);
    std::vector<std::vector<DrawPt>> out;
    if (pts.empty()) {
        return out;
    }
    const auto px = [&](DrawPt p) { return DrawPt{origin.x + p.x * size.x, origin.y + p.y * size.y}; };
    if (stroke.shape == "arrow" && pts.size() >= 2) {
        const DrawPt a = px(pts.front());
        const DrawPt b = px(pts.back());
        out.push_back({a, b});
        const float len = dist(a, b);
        if (len > 1e-3f) {
            const float head = std::min(headLength, len * 0.6f);
            const float ux = (b.x - a.x) / len;
            const float uy = (b.y - a.y) / len;
            const float c = std::cos(0.5f);
            const float s = std::sin(0.5f);
            // The barbs: the reversed direction turned either way.
            const DrawPt l{b.x + (-ux * c - -uy * s) * head, b.y + (-ux * s + -uy * c) * head};
            const DrawPt r{b.x + (-ux * c + -uy * s) * head, b.y + (ux * s + -uy * c) * head};
            out.push_back({l, b, r});
        }
        return out;
    }
    std::vector<DrawPt> line = smoothPath(pts);
    for (DrawPt& p : line) {
        p = px(p);
    }
    if (line.size() == 1) {
        line.push_back(line.front());
    }
    out.push_back(std::move(line));
    return out;
}

bool strokeWorthKeeping(const StrokeData& stroke, float minTravel) {
    const std::vector<DrawPt> pts = pointsOf(stroke);
    if (pts.size() < 2) {
        return false;
    }
    float minX = pts[0].x, maxX = pts[0].x, minY = pts[0].y, maxY = pts[0].y;
    for (const DrawPt& p : pts) {
        minX = std::min(minX, p.x);
        maxX = std::max(maxX, p.x);
        minY = std::min(minY, p.y);
        maxY = std::max(maxY, p.y);
    }
    return std::max(maxX - minX, maxY - minY) >= minTravel;
}

float rasterWidth(std::uint32_t width, std::uint32_t height) {
    return std::clamp(static_cast<float>(std::max(width, height)) / 300.0f, 3.0f, 14.0f);
}

float rasterHead(std::uint32_t width, std::uint32_t height) {
    return rasterWidth(width, height) * (kArrowHeadScreen / kPenScreenWidth);
}

namespace {

void paintSegment(std::vector<std::uint8_t>& rgba, std::uint32_t w, std::uint32_t h, DrawPt a, DrawPt b, float radius,
                  std::uint8_t r, std::uint8_t g, std::uint8_t bl) {
    const float pad = radius + 1.0f;
    const int x0 = std::max(0, static_cast<int>(std::floor(std::min(a.x, b.x) - pad)));
    const int x1 = std::min(static_cast<int>(w) - 1, static_cast<int>(std::ceil(std::max(a.x, b.x) + pad)));
    const int y0 = std::max(0, static_cast<int>(std::floor(std::min(a.y, b.y) - pad)));
    const int y1 = std::min(static_cast<int>(h) - 1, static_cast<int>(std::ceil(std::max(a.y, b.y) + pad)));
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            const float d = distToSegment(DrawPt{static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f}, a, b);
            const float cover = std::clamp(radius + 0.5f - d, 0.0f, 1.0f);
            if (cover <= 0.0f) {
                continue;
            }
            std::uint8_t* px = &rgba[(static_cast<std::size_t>(y) * w + static_cast<std::size_t>(x)) * 4];
            px[0] = static_cast<std::uint8_t>(px[0] + (r - px[0]) * cover);
            px[1] = static_cast<std::uint8_t>(px[1] + (g - px[1]) * cover);
            px[2] = static_cast<std::uint8_t>(px[2] + (bl - px[2]) * cover);
        }
    }
}

} // namespace

void paintStrokes(std::vector<std::uint8_t>& rgba, std::uint32_t width, std::uint32_t height,
                  const std::vector<StrokeData>& strokes) {
    if (rgba.size() < static_cast<std::size_t>(width) * height * 4) {
        return;
    }
    const float pen = rasterWidth(width, height);
    const float outline = std::max(1.0f, pen * (kPenScreenOutline / kPenScreenWidth));
    std::vector<std::vector<std::vector<DrawPt>>> lines;
    for (const StrokeData& s : strokes) {
        lines.push_back(strokePolylines(s, DrawPt{0.0f, 0.0f}, DrawPt{static_cast<float>(width), static_cast<float>(height)},
                                        rasterHead(width, height)));
    }
    for (int pass = 0; pass < 2; ++pass) {
        const float radius = pass == 0 ? pen * 0.5f + outline : pen * 0.5f;
        for (const auto& stroke : lines) {
            for (const auto& poly : stroke) {
                for (std::size_t i = 0; i + 1 < poly.size(); ++i) {
                    if (pass == 0) {
                        paintSegment(rgba, width, height, poly[i], poly[i + 1], radius, kOutlineLevel, kOutlineLevel,
                                     kOutlineLevel);
                    } else {
                        paintSegment(rgba, width, height, poly[i], poly[i + 1], radius, kPenRed, kPenGreen, kPenBlue);
                    }
                }
            }
        }
    }
}

} // namespace avgen::ui::workspace
