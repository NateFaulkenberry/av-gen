#include "ui/edit/direction_logic.hpp"

#include "app/camera_director.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>

namespace avgen::ui::edit {

using nlohmann::json;

const std::vector<DirectionRow>& directionRows() {
    static const std::vector<DirectionRow> rows = [] {
        std::vector<DirectionRow> r;
        {
            DirectionRow row{.key = "mode", .label = "Shot mode", .kind = DirectionKind::Choice};
            row.choices = {"continuous", "edited", "song"};
            row.shown = {"Continuous shot", "Edited sequence", "Song"};
            row.tip = "How the director cuts: one unbroken take, a cut list, or the song's own sections.";
            r.push_back(std::move(row));
        }
        r.push_back({.key = "minShot", .label = "Shortest shot", .tip = "Below this a section is folded into its neighbour rather than given a cut.",
                     .kind = DirectionKind::Seconds, .lo = 0.5, .hi = 120.0});
        r.push_back({.key = "minBuildShot", .label = "Shortest build shot", .tip = "A build exists to end, so it may be cut shorter than this.",
                     .kind = DirectionKind::Seconds, .lo = 0.5, .hi = 120.0});
        r.push_back({.key = "maxShot", .label = "Longest shot", .tip = "A longer passage becomes several shots inside one section.",
                     .kind = DirectionKind::Seconds, .lo = 1.0, .hi = 600.0});
        r.push_back({.key = "maxSpeed", .label = "Fastest camera", .tip = "Metres per second. 0 leaves the cut as it was.",
                     .kind = DirectionKind::MetersPerSecond, .lo = 0.0, .hi = 2000.0});
        r.push_back({.key = "maxSwing", .label = "Fastest view swing", .tip = "Degrees per second. 0 leaves the cut as it was.",
                     .kind = DirectionKind::DegreesPerSecond, .lo = 0.0, .hi = 720.0});
        r.push_back({.key = "dwell", .label = "Shots per subject", .tip = "Consecutive shots one subject keeps before the rotation moves on.",
                     .kind = DirectionKind::Count, .lo = 1.0, .hi = 12.0});
        {
            DirectionRow row{.key = "autonomy", .label = "Song freedom", .kind = DirectionKind::Choice};
            row.choices = {"locked", "guided", "expressive"};
            row.shown = {"Locked", "Guided", "Expressive"};
            row.tip = "How freely Song mode may depart from the plan. Only Song mode reads it.";
            r.push_back(std::move(row));
        }
        r.push_back({.key = "seed", .label = "Seed", .tip = "The same seed and heroes make the same film; change it to ask for a different edit.",
                     .kind = DirectionKind::Seed, .lo = 0.0, .hi = 1.0e9});
        return r;
    }();
    return rows;
}

json directionDefaults() { return app::AutoDirectorSettings{}.toJson(); }

json parseDirection(const json& content) {
    json out = directionDefaults();
    if (const auto it = content.find("autoDirector"); it != content.end() && it->is_object()) {
        for (const auto& [k, v] : it->items()) {
            out[k] = v;
        }
    }
    return out;
}

std::string directionRefusal(const json& current, const std::string& key, const json& value) {
    json next = current;
    next[key] = value;
    const auto parsed = app::AutoDirectorSettings::fromJson(next);
    return parsed ? std::string{} : parsed.error().message;
}

json directionPatch(const json& current, const std::string& key, const json& value) {
    const std::string path = "/autoDirector/" + key;
    json was = current.contains(key) ? current.at(key) : directionDefaults().value(key, json());
    return json::array({json{{"op", "test"}, {"path", path}, {"value", std::move(was)}},
                        json{{"op", "replace"}, {"path", path}, {"value", value}}});
}

std::string directionLabel(const DirectionRow& row, const json& value) {
    std::string shown;
    if (row.kind == DirectionKind::Choice && value.is_string()) {
        const auto it = std::find(row.choices.begin(), row.choices.end(), value.get<std::string>());
        shown = it == row.choices.end() ? value.get<std::string>() : row.shown[static_cast<std::size_t>(it - row.choices.begin())];
    } else if (value.is_number_integer()) {
        shown = std::to_string(value.get<long long>());
    } else if (value.is_number()) {
        shown = fmt::format("{:g}", value.get<double>());
    } else {
        shown = value.dump();
    }
    return fmt::format("Direction {}: {}", row.label, shown);
}

// ---- the shot spans ------------------------------------------------------------------------------------------------

std::vector<SpanRow> parseSpans(const json& content) {
    std::vector<SpanRow> out;
    const auto it = content.find("cameraShotSpans");
    if (it == content.end() || !it->is_array()) {
        return out;
    }
    for (std::size_t i = 0; i < it->size(); ++i) {
        const json& s = (*it)[i];
        if (!s.is_object()) {
            continue;
        }
        SpanRow r;
        r.index = i;
        r.start = s.value("start", 0.0);
        r.end = s.value("end", 0.0);
        r.travel = s.value("travel", false);
        r.spotlight = s.value("spotlight", false);
        r.subject = s.value("subject", std::string{});
        out.push_back(std::move(r));
    }
    return out;
}

double clampSpanEnd(double start, double end) { return std::max(end, start + kMinSpanSeconds); }
double clampSpanStart(double start, double end) { return std::clamp(start, 0.0, end - kMinSpanSeconds); }

namespace {

std::string at(const SpanRow& row) { return "/cameraShotSpans/" + std::to_string(row.index); }

std::string clock(double seconds) {
    const int whole = static_cast<int>(seconds);
    return fmt::format("{}:{:04.1f}", whole / 60, seconds - 60.0 * (whole / 60));
}

} // namespace

json spanFieldPatch(const SpanRow& row, const std::string& key, const json& value) {
    json was;
    if (key == "start") {
        was = row.start;
    } else if (key == "end") {
        was = row.end;
    } else if (key == "travel") {
        was = row.travel;
    } else if (key == "spotlight") {
        was = row.spotlight;
    } else {
        was = row.subject;
    }
    // The span itself must still be where the read saw it: its other end is the guard.
    json ops = json::array();
    ops.push_back(json{{"op", "test"}, {"path", at(row) + "/" + (key == "start" ? "end" : "start")},
                       {"value", key == "start" ? row.end : row.start}});
    ops.push_back(json{{"op", "replace"}, {"path", at(row) + "/" + key}, {"value", value}});
    return ops;
}

json spanAddPatch(double start, double lengthSeconds) {
    return json::array({json{{"op", "add"},
                             {"path", "/cameraShotSpans/-"},
                             {"value", json{{"start", start},
                                            {"end", start + std::max(lengthSeconds, kMinSpanSeconds)},
                                            {"travel", false},
                                            {"spotlight", false},
                                            {"subject", ""},
                                            {"subjectPosition", json::array({0.0, 0.0, 0.0})},
                                            {"subjectRadius", 1.0}}}}});
}

json spanRemovePatch(const SpanRow& row) {
    return json::array({json{{"op", "test"}, {"path", at(row) + "/start"}, {"value", row.start}},
                        json{{"op", "test"}, {"path", at(row) + "/end"}, {"value", row.end}},
                        json{{"op", "remove"}, {"path", at(row)}}});
}

std::string spanName(const SpanRow& row) { return clock(row.start) + " - " + clock(row.end); }

std::string spanLabel(const SpanRow& row, const std::string& what) { return fmt::format("Shot span {}: {}", spanName(row), what); }

std::vector<std::string> directionPointers() {
    std::vector<std::string> out;
    for (const DirectionRow& r : directionRows()) {
        out.push_back(r.pointer());
    }
    out.push_back("/cameraShotSpans");
    return out;
}

} // namespace avgen::ui::edit
