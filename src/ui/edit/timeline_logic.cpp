#include "ui/edit/timeline_logic.hpp"

#include "ui/edit/transport_logic.hpp"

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
std::string valueText(const json& v) {
    if (v.is_number()) {
        return fmt::format("{:.3g}", v.get<double>());
    }
    if (v.is_array() && v.size() == 1) {
        return valueText(v[0]);
    }
    if (v.is_array()) {
        std::string out = "[";
        for (std::size_t i = 0; i < v.size() && i < 4; ++i) {
            out += (i ? ", " : "") + valueText(v[i]);
        }
        return out + (v.size() > 4 ? ", ...]" : "]");
    }
    return v.is_string() ? v.get<std::string>() : v.dump();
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

std::vector<std::string> ownedTargets(const json& r) {
    std::vector<std::string> out;
    if (const auto it = r.find("ownedBySequence"); it != r.end() && it->is_array()) {
        for (const json& t : *it) {
            if (t.is_string()) {
                out.push_back(t.get<std::string>());
            }
        }
    }
    return out;
}

TimelineView parseTimeline(const json& r, const std::vector<std::string>& owned, double minimumDuration) {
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
    if (const auto t = c->find("timeline"); t != c->end() && t->is_object()) {
        if (const auto tracks = t->find("tracks"); tracks != t->end() && tracks->is_array()) {
            for (std::size_t i = 0; i < tracks->size(); ++i) {
                const json& e = (*tracks)[i];
                if (!e.is_object()) {
                    continue;
                }
                TrackRow row;
                row.index = i;
                row.target = text(e, "target");
                row.component = static_cast<int>(number(e, "component", -1.0));
                row.timeBase = text(e, "timeBase").empty() ? "seconds" : text(e, "timeBase");
                row.enabled = e.value("enabled", true);
                row.ownedBySequence = std::find(owned.begin(), owned.end(), row.target) != owned.end();
                if (const auto keys = e.find("keys"); keys != e.end() && keys->is_array()) {
                    for (const json& k : *keys) {
                        if (!k.is_object()) {
                            continue;
                        }
                        KeyRow key;
                        key.time = number(k, "time");
                        key.value = k.contains("value") ? valueText(k["value"]) : std::string{};
                        key.interp = text(k, "interp");
                        if (row.timeBase == "seconds") {
                            v.duration = std::max(v.duration, key.time);
                        }
                        row.keys.push_back(std::move(key));
                    }
                }
                v.tracks.push_back(std::move(row));
            }
        }
    }
    return v;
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
