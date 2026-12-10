#include "ui/edit/timeline_logic.hpp"

#include "ui/edit/transport_logic.hpp"
#include "ui/kit/property_row_logic.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>

namespace avgen::ui::edit {

using nlohmann::json;

namespace {

double number(const json& j, const char* key, double fallback = 0.0) {
    const auto it = j.find(key);
    return it != j.end() && it->is_number() ? it->get<double>() : fallback;
}
std::string text(const json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string{};
}
json op(const char* o, std::string path, json value = nullptr) {
    json j{{"op", o}, {"path", std::move(path)}};
    if (!value.is_null()) {
        j["value"] = std::move(value);
    }
    return j;
}
// "0.2" for a one-component key (the engine writes `[0.2]`), "[0.5, 0.1]" for more.
std::string valueText(const json& v) {
    if (v.is_number()) {
        return fmt::format("{:.4g}", v.get<double>());
    }
    if (v.is_array()) {
        if (v.size() == 1) {
            return valueText(v[0]);
        }
        std::string out = "[";
        for (std::size_t i = 0; i < v.size(); ++i) {
            out += (i == 0 ? "" : ", ") + valueText(v[i]);
        }
        return out + "]";
    }
    return "-";
}
constexpr double kSameTime = 1e-6; // the engine's own tolerance for "the same key" (ADR-2408)

} // namespace

std::size_t TimelineView::totalKeys() const {
    std::size_t n = 0;
    for (const TrackRow& t : tracks) {
        n += t.keys.size();
    }
    return n;
}

TimelineView parseSequence(const json& r, double minimumDuration) {
    TimelineView v;
    const auto c = r.find("content");
    if (c == r.end() || !c->is_object()) {
        return v;
    }
    v.haveDocument = true;
    v.duration = minimumDuration;
    if (const auto s = c->find("sequence"); s != c->end() && s->is_object()) {
        if (const auto shots = s->find("shots"); shots != s->end() && shots->is_array()) {
            for (std::size_t i = 0; i < shots->size(); ++i) {
                const json& e = (*shots)[i];
                if (!e.is_object()) {
                    continue;
                }
                ShotRow row;
                row.index = i;
                row.name = text(e, "name");
                row.start = number(e, "start");
                row.duration = number(e, "duration", 8.0);
                row.scene = text(e, "scene");
                v.duration = std::max(v.duration, row.end());
                v.shots.push_back(std::move(row));
            }
        }
        if (const auto markers = s->find("markers"); markers != s->end() && markers->is_array()) {
            for (std::size_t i = 0; i < markers->size(); ++i) {
                const json& e = (*markers)[i];
                if (!e.is_object()) {
                    continue;
                }
                const std::string kind = text(e, "kind").empty() ? "section" : text(e, "kind");
                if (kind == "beat") {
                    ++v.beatMarkers;
                    continue;
                }
                MarkerRow row;
                row.index = i;
                row.time = number(e, "time");
                row.name = text(e, "name");
                row.kind = kind;
                v.duration = std::max(v.duration, row.time);
                v.markers.push_back(std::move(row));
            }
        }
        v.duration = std::max(v.duration, number(*s, "duration"));
    }
    std::stable_sort(v.markers.begin(), v.markers.end(), [](const MarkerRow& a, const MarkerRow& b) { return a.time < b.time; });
    return v;
}

std::vector<TrackRow> parseTracks(const json& r) {
    std::vector<TrackRow> out;
    std::vector<std::string> owned;
    if (const auto it = r.find("ownedBySequence"); it != r.end() && it->is_array()) {
        for (const json& t : *it) {
            if (t.is_string()) {
                owned.push_back(t.get<std::string>());
            }
        }
    }
    const auto tracks = r.find("tracks");
    if (tracks == r.end() || !tracks->is_array()) {
        return out;
    }
    for (const json& e : *tracks) {
        const auto times = e.is_object() ? e.find("keyDetails") : json::const_iterator{};
        if (!e.is_object() || times == e.end() || !times->is_array()) {
            continue;
        }
        TrackRow row;
        row.index = static_cast<std::size_t>(number(e, "index", static_cast<double>(out.size())));
        row.target = text(e, "target");
        row.component = static_cast<int>(number(e, "component", -1.0));
        row.timeBase = text(e, "timeBase").empty() ? "seconds" : text(e, "timeBase");
        row.enabled = e.value("enabled", true);
        row.ownedBySequence = std::find(owned.begin(), owned.end(), row.target) != owned.end();
        for (const json& k : *times) {
            if (k.is_object() && k.contains("time") && k.at("time").is_number()) {
                row.keys.push_back(KeyRow{k.at("time").get<double>(), valueText(k.contains("value") ? k.at("value") : json{}), text(k, "interp")});
            }
        }
        out.push_back(std::move(row));
    }
    return out;
}

TimelineView mergeTimeline(TimelineView v, std::vector<TrackRow> tracks, double minimumDuration) {
    v.haveTracks = true;
    v.duration = std::max(v.duration, minimumDuration);
    for (const TrackRow& t : tracks) {
        if (t.timeBase == "seconds") {
            for (const KeyRow& k : t.keys) {
                v.duration = std::max(v.duration, k.time);
            }
        }
    }
    v.tracks = std::move(tracks);
    return v;
}

std::string trackName(const TrackRow& t) {
    const std::string name = kit::readableLabel({}, t.target);
    return t.component >= 0 ? fmt::format("{} [{}]", name, t.component) : name;
}

json keyAddress(const TrackRow& track, double time) {
    return json{{"target", track.target}, {"component", track.component}, {"time", time}};
}

json moveKeyArgs(const TrackRow& track, double time, double newTime) {
    json a = keyAddress(track, time);
    a["newTime"] = newTime;
    return a;
}

json deleteKeyArgs(const TrackRow& track, double time) { return keyAddress(track, time); }

std::string moveRefusal(const TrackRow& track, double time, double newTime) {
    if (!std::isfinite(newTime) || newTime < 0.0) {
        return "A key cannot sit before the start.";
    }
    for (const KeyRow& k : track.keys) {
        if (std::abs(k.time - time) > kSameTime && std::abs(k.time - newTime) <= kSameTime) {
            return "There is already a key there. A move never replaces one.";
        }
    }
    return {};
}

std::string deleteRefusal(const TrackRow& track) {
    return track.keys.size() <= 1 ? "This is the track's only key. Remove the track in Advanced instead." : std::string{};
}

namespace {
json shotTest(const ShotRow& shot) { return op("test", "/sequence/shots/" + std::to_string(shot.index) + "/name", shot.name); }
} // namespace

json shotFieldPatch(const ShotRow& shot, const std::string& field, const json& value) {
    return json::array({shotTest(shot), op("add", "/sequence/shots/" + std::to_string(shot.index) + "/" + field, value)});
}

json removeShotPatch(const ShotRow& shot) {
    return json::array({shotTest(shot), op("remove", "/sequence/shots/" + std::to_string(shot.index))});
}

json removeMarkerPatch(const MarkerRow& marker) {
    const std::string at = "/sequence/markers/" + std::to_string(marker.index);
    return json::array({op("test", at + "/name", marker.name), op("remove", at)});
}

std::string shotFieldRefusal(const std::string& field, const json& value) {
    if (field == "name") {
        return value.is_string() && !value.get<std::string>().empty() ? std::string{} : "A shot needs a name.";
    }
    if (!value.is_number() || !std::isfinite(value.get<double>())) {
        return "That is not a time.";
    }
    if (field == "start" && value.get<double>() < 0.0) {
        return "A shot cannot start before the piece does.";
    }
    if (field == "duration" && value.get<double>() <= 0.0) {
        return "A shot needs some length.";
    }
    return {};
}

json addMarkerArgs(double time, const std::string& name, bool cue) {
    return json{{"time", std::max(0.0, time)}, {"name", name}, {"kind", cue ? "cue" : "section"}};
}

json addShotArgs(double start, double duration, const std::string& name) {
    return json{{"start", std::max(0.0, start)}, {"duration", duration > 0.0 ? duration : 8.0}, {"name", name}};
}

std::string defaultMarkerName(const TimelineView& view, bool cue) {
    return fmt::format("{} {}", cue ? "Cue" : "Section", view.markers.size() + 1);
}
std::string defaultShotName(const TimelineView& view) { return fmt::format("Shot {}", view.shots.size() + 1); }

std::vector<bool> rulerLabelsShown(const std::vector<float>& xs, const std::vector<float>& widths, float gap) {
    std::vector<bool> shown(xs.size(), false);
    float end = -1.0e30f;
    for (std::size_t i = 0; i < xs.size(); ++i) {
        if (xs[i] >= end) {
            shown[i] = true;
            end = xs[i] + (i < widths.size() ? widths[i] : 0.0f) + gap;
        }
    }
    return shown;
}

double rulerX(double seconds, double duration, double width) {
    return duration > 0.0 ? std::clamp(seconds / duration, 0.0, 1.0) * width : 0.0;
}
double rulerSeconds(double x, double duration, double width) {
    return width > 0.0 ? std::clamp(x / width, 0.0, 1.0) * duration : 0.0;
}

std::string keyTimeText(double time, const std::string& timeBase) {
    return timeBase == "beats" ? fmt::format("{:.2f} beats", time) : clockText(time);
}

} // namespace avgen::ui::edit
