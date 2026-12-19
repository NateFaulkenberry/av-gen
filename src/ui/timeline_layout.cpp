#include "ui/timeline_layout.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>

namespace avgen::ui {

float densityHeight(TrackDensity d) {
    switch (d) {
    case TrackDensity::Compact: return 22.0f;
    case TrackDensity::Normal: return 32.0f;
    case TrackDensity::Expanded: return 48.0f;
    }
    return 32.0f;
}

float groupHeaderHeight(TrackDensity d) { return std::min(densityHeight(d), kGroupHeaderMax); }

std::string_view densityName(TrackDensity d) {
    switch (d) {
    case TrackDensity::Compact: return "compact";
    case TrackDensity::Normal: return "normal";
    case TrackDensity::Expanded: return "expanded";
    }
    return "normal";
}

const char* densityLabel(TrackDensity d) {
    switch (d) {
    case TrackDensity::Compact: return "Compact";
    case TrackDensity::Normal: return "Normal";
    case TrackDensity::Expanded: return "Expanded";
    }
    return "Normal";
}

std::optional<TrackDensity> densityFromName(std::string_view name) {
    for (const TrackDensity d : kTrackDensities) {
        if (densityName(d) == name) {
            return d;
        }
    }
    return std::nullopt;
}

TrackDensity effectiveDensity(std::string_view projectDensity, TrackDensity studioDefault) {
    return densityFromName(projectDensity).value_or(studioDefault);
}

void rowOffsetsFor(std::span<const seq::GroupRow> rows, TrackDensity density,
                   const std::map<std::string, std::string>& perTrack, float zoom, float gap, std::vector<float>& out) {
    const float z = zoom > 0.0f ? zoom : 1.0f;
    out.clear();
    out.reserve(rows.size() + 1);
    float y = 0.0f;
    out.push_back(y);
    for (const seq::GroupRow& row : rows) {
        float h = 0.0f;
        if (row.kind != seq::GroupRow::Kind::Actor) {
            // A group or section header, and (ADR-3050) a parameter track or route row, which shows keys and spans and
            // no clip labels: never taller than a header.
            h = groupHeaderHeight(density);
        } else {
            TrackDensity own = density;
            if (const auto it = perTrack.find(row.id); it != perTrack.end()) {
                own = densityFromName(it->second).value_or(density);
            }
            h = densityHeight(own);
        }
        y += h * z + gap;
        out.push_back(y);
    }
}

ClipLabel clipLabelFor(std::string_view clip, float speed, float room,
                       const std::function<float(std::string_view)>& measure) {
    if (clip.empty() || room <= 0.0f) {
        return {};
    }
    if (std::fabs(speed - 1.0f) > 1e-3f) {
        std::string full = fmt::format("{}  {:g}x", clip, static_cast<double>(speed));
        if (measure(full) <= room) {
            return {ClipLabelTier::Full, std::move(full)};
        }
    }
    if (measure(clip) <= room) {
        return {ClipLabelTier::Name, std::string(clip)};
    }
    // The longest start of the name that fits with an ellipsis; two characters at least, or the block stays bare.
    // Cut on a whole UTF-8 character.
    std::size_t best = 0;
    std::size_t at = 0;
    while (at < clip.size()) {
        std::size_t next = at + 1;
        while (next < clip.size() && (static_cast<unsigned char>(clip[next]) & 0xC0u) == 0x80u) {
            ++next;
        }
        std::string candidate(clip.substr(0, next));
        candidate += kEllipsis;
        if (measure(candidate) > room) {
            break;
        }
        best = next;
        at = next;
    }
    std::size_t characters = 0;
    for (std::size_t i = 0; i < best; ++i) {
        characters += (static_cast<unsigned char>(clip[i]) & 0xC0u) != 0x80u ? 1 : 0;
    }
    if (characters < 2) {
        return {};
    }
    std::string text(clip.substr(0, best));
    text += kEllipsis;
    return {ClipLabelTier::Short, std::move(text)};
}

} // namespace avgen::ui
