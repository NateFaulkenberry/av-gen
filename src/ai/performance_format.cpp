#include "ai/performance_format.hpp"

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>

namespace avgen::ai {
namespace {

using nlohmann::json;

constexpr std::size_t kMostProblems = 20;
constexpr std::size_t kMostText = 400;

const std::vector<std::string> kPlaces{"side", "front", "offer", "stop", "point", "wide", "raised"};
const std::vector<std::string> kTouches{"knee", "thigh", "hip", "belly", "chest", "chin", "mouth", "brow", "head_side", "head_back"};
const std::vector<std::string> kLandmarks{"shoulder", "hip", "knee", "head", "chest", "belly", "root"};
const std::vector<std::string> kAnchors{"root", "hips", "head", "chest", "knee", "thigh"};
const std::vector<std::string> kParts{"arms", "legs", "head", "torso"};

class Reader {
public:
    explicit Reader(CheckedPerformance& out) : out_(out) {}

    void problem(const std::string& where, const std::string& what) {
        if (out_.problems.size() < kMostProblems) {
            out_.problems.push_back(where + ": " + what);
        } else if (out_.problems.size() == kMostProblems) {
            out_.problems.emplace_back("... and more");
        }
    }

    bool object(const json& v, const std::string& where, const std::vector<std::string>& keys) {
        if (!v.is_object()) {
            problem(where, "is not an object");
            return false;
        }
        for (const auto& [k, unused] : v.items()) {
            if (std::ranges::find(keys, k) == keys.end()) {
                problem(where, fmt::format("has no '{}'; it takes {}", shortText(k, 40), fmt::join(keys, ", ")));
            }
        }
        return true;
    }

    std::optional<double> number(const json& v, const std::string& where, double lo, double hi) {
        if (!v.is_number() || !std::isfinite(v.get<double>())) {
            problem(where, "is not a number");
            return std::nullopt;
        }
        const double x = v.get<double>();
        if (x < lo || x > hi) {
            problem(where, fmt::format("is {}; it goes from {} to {}", x, lo, hi));
            return std::nullopt;
        }
        return x;
    }

    void numberInto(json& to, const json& from, const char* key, const std::string& where, double lo, double hi) {
        if (const auto it = from.find(key); it != from.end()) {
            if (const auto x = number(*it, where + "." + key, lo, hi)) {
                to[key] = *x;
            }
        }
    }

    std::optional<json> numbers(const json& v, const std::string& where, std::size_t count, double lo, double hi) {
        if (!v.is_array() || v.size() != count) {
            problem(where, fmt::format("is not a list of {} numbers", count));
            return std::nullopt;
        }
        json out = json::array();
        for (std::size_t i = 0; i < count; ++i) {
            const auto x = number(v[i], fmt::format("{}[{}]", where, i), lo, hi);
            if (!x) {
                return std::nullopt;
            }
            out.push_back(*x);
        }
        return out;
    }

    void numbersInto(json& to, const json& from, const char* key, const std::string& where, std::size_t count, double lo, double hi) {
        if (const auto it = from.find(key); it != from.end()) {
            if (auto x = numbers(*it, where + "." + key, count, lo, hi)) {
                to[key] = std::move(*x);
            }
        }
    }

    void wordInto(json& to, const json& from, const char* key, const std::string& where, const std::vector<std::string>& words) {
        const auto it = from.find(key);
        if (it == from.end()) {
            return;
        }
        if (!it->is_string() || std::ranges::find(words, it->get<std::string>()) == words.end()) {
            problem(where + "." + key, fmt::format("{} is not one of {}", shortText(it->dump(), 60), fmt::join(words, ", ")));
            return;
        }
        to[key] = *it;
    }

    void flagInto(json& to, const json& from, const char* key, const std::string& where) {
        if (const auto it = from.find(key); it != from.end()) {
            if (it->is_boolean()) {
                to[key] = *it;
            } else {
                problem(where + "." + key, "is not true or false");
            }
        }
    }

    void textInto(json& to, const json& from, const char* key, const std::string& where) {
        if (const auto it = from.find(key); it != from.end()) {
            if (!it->is_string() || it->get_ref<const std::string&>().size() > kMostText) {
                problem(where + "." + key, fmt::format("is not a text of at most {} characters", kMostText));
            } else {
                to[key] = *it;
            }
        }
    }

    // A direction or a place given as (out, forward, up); a direction has a length.
    void directionInto(json& to, const json& from, const char* key, const std::string& where) {
        if (const auto it = from.find(key); it != from.end()) {
            if (auto x = numbers(*it, where + "." + key, 3, -5.0, 5.0)) {
                if (std::hypot((*x)[0].get<double>(), (*x)[1].get<double>(), (*x)[2].get<double>()) < 0.01) {
                    problem(where + "." + key, "has no direction");
                    return;
                }
                to[key] = std::move(*x);
            }
        }
    }

    const json* list(const json& from, const char* key, const std::string& where, std::size_t most) {
        const auto it = from.find(key);
        if (it == from.end()) {
            return nullptr;
        }
        if (!it->is_array() || it->size() > most) {
            problem(where + key, fmt::format("is not a list of at most {}", most));
            return nullptr;
        }
        return &*it;
    }

private:
    CheckedPerformance& out_;
};

bool parallel(const json& a, const json& b) {
    double ab = 0.0;
    double aa = 0.0;
    double bb = 0.0;
    for (std::size_t i = 0; i < 3; ++i) {
        const double x = a[i].get<double>();
        const double y = b[i].get<double>();
        ab += x * y;
        aa += x * x;
        bb += y * y;
    }
    return ab * ab > 0.995 * aa * bb;
}

json hand(Reader& r, const json& h, const std::string& where) {
    json out = json::object();
    const bool on = h.is_object() && h.contains("on");
    if (!r.object(h, where, on ? std::vector<std::string>{"on", "fingers", "palm", "elbow", "side"}
                               : std::vector<std::string>{"at", "place", "anchor", "fingers", "palm", "elbow"})) {
        return out;
    }
    if (on) {
        r.wordInto(out, h, "on", where, performanceHandSpots());
        r.wordInto(out, h, "side", where, {"L", "R"});
    } else {
        std::vector<std::string> landmarks = kLandmarks;
        for (const std::string& l : kLandmarks) {
            landmarks.push_back(l + "*");
        }
        if (!h.contains("at") || !h.contains("place")) {
            r.problem(where, "says neither `on` (a named place) nor `at` with a `place`");
            return out;
        }
        r.wordInto(out, h, "at", where, landmarks);
        r.numbersInto(out, h, "place", where, 3, -2.0, 2.0);
        r.wordInto(out, h, "anchor", where, kAnchors);
    }
    r.directionInto(out, h, "fingers", where);
    r.directionInto(out, h, "palm", where);
    r.directionInto(out, h, "elbow", where);
    if (!on && out.contains("fingers") != out.contains("palm")) {
        r.problem(where, "gives `fingers` without `palm`, or `palm` without `fingers`; a hand's turn needs both");
    } else if (out.contains("fingers") && out.contains("palm") && parallel(out["fingers"], out["palm"])) {
        r.problem(where, "`fingers` and `palm` point along the same line; the palm looks across the fingers");
    }
    return out;
}

json foot(Reader& r, const json& f, const std::string& where) {
    json out = json::object();
    if (r.object(f, where, {"out", "forward", "up", "turn", "pitch"})) {
        r.numberInto(out, f, "out", where, -1.0, 1.0);
        r.numberInto(out, f, "forward", where, -1.5, 1.5);
        r.numberInto(out, f, "up", where, 0.0, 1.2);
        r.numberInto(out, f, "turn", where, -180.0, 180.0);
        r.numberInto(out, f, "pitch", where, -70.0, 70.0);
    }
    return out;
}

template <typename Each>
void bothSides(Reader& r, json& to, const json& from, const char* key, const std::string& where, Each each) {
    const auto it = from.find(key);
    if (it == from.end() || !r.object(*it, where + "." + key, {"L", "R"})) {
        return;
    }
    json out = json::object();
    for (const char* s : {"L", "R"}) {
        if (it->contains(s)) {
            out[s] = each(it->at(s), fmt::format("{}.{}.{}", where, key, s));
        }
    }
    to[key] = std::move(out);
}

json pose(Reader& r, const json& p, const std::string& where, double seconds, double& last) {
    json out = json::object();
    if (!r.object(p, where, {"at", "say", "takes", "lead", "strike", "hips", "hips_turn", "spine", "head", "shoulders", "weight", "hands",
                             "curl", "feet"})) {
        return out;
    }
    if (!p.contains("at")) {
        r.problem(where, "has no `at`, the second it is arrived at");
        return out;
    }
    r.numberInto(out, p, "at", where, 0.0, seconds);
    if (out.contains("at")) {
        const double at = out["at"].get<double>();
        if (at <= last + 1e-6 && last >= 0.0) {
            r.problem(where + ".at", fmt::format("is {}, not after the pose before it ({})", at, last));
        } else if (last >= 0.0 && at - last < 0.05) {
            r.problem(where + ".at", fmt::format("is {:.3f} s after the pose before it; no body moves in under 0.05 s", at - last));
        }
        last = at;
    }
    r.textInto(out, p, "say", where);
    r.numberInto(out, p, "takes", where, 0.05, 10.0);
    r.numberInto(out, p, "lead", where, 0.0, 0.5);
    r.flagInto(out, p, "strike", where);
    r.numbersInto(out, p, "hips", where, 3, -1.5, 1.5);
    r.numbersInto(out, p, "hips_turn", where, 3, -120.0, 120.0);
    r.numbersInto(out, p, "spine", where, 3, -120.0, 120.0);
    r.numbersInto(out, p, "head", where, 3, -100.0, 100.0);
    r.numberInto(out, p, "weight", where, -1.0, 1.0);
    if (p.contains("shoulders") && p["shoulders"].is_object()) {
        bothSides(r, out, p, "shoulders", where, [&](const json& v, const std::string& w) {
            return r.numbers(v, w, 2, -60.0, 60.0).value_or(json::array({0, 0}));
        });
    } else {
        r.numbersInto(out, p, "shoulders", where, 2, -60.0, 60.0);
    }
    if (p.contains("curl") && p["curl"].is_object()) {
        bothSides(r, out, p, "curl", where, [&](const json& v, const std::string& w) { return json(r.number(v, w, 0.0, 1.0).value_or(0.0)); });
    } else {
        r.numberInto(out, p, "curl", where, 0.0, 1.0);
    }
    bothSides(r, out, p, "hands", where, [&](const json& v, const std::string& w) { return hand(r, v, w); });
    bothSides(r, out, p, "feet", where, [&](const json& v, const std::string& w) { return foot(r, v, w); });
    return out;
}

// [[second, value], ...] with the seconds rising.
void curveInto(Reader& r, json& to, const json& from, const char* key, const std::string& where, double t0, double t1, double lo, double hi) {
    const auto it = from.find(key);
    if (it == from.end()) {
        return;
    }
    const std::string w = where + "." + key;
    if (!it->is_array() || it->size() < 2 || it->size() > 64) {
        r.problem(w, "is not a list of 2 to 64 [second, value] pairs");
        return;
    }
    json out = json::array();
    double last = -1.0;
    for (std::size_t i = 0; i < it->size(); ++i) {
        const json& pair = (*it)[i];
        const std::string wi = fmt::format("{}[{}]", w, i);
        if (!pair.is_array() || pair.size() != 2) {
            r.problem(wi, "is not a [second, value] pair");
            return;
        }
        const auto t = r.number(pair[0], wi + "[0]", t0, t1);
        const auto v = r.number(pair[1], wi + "[1]", lo, hi);
        if (!t || !v) {
            return;
        }
        if (*t <= last) {
            r.problem(wi, "is not after the pair before it");
            return;
        }
        last = *t;
        out.push_back(json::array({*t, *v}));
    }
    to[key] = std::move(out);
}

json clip(Reader& r, const json& c, const std::string& where, double seconds, const PerformanceRules& rules, std::set<std::string>& used,
          bool hasPath) {
    json out = json::object();
    if (!r.object(c, where, {"clip", "at", "until", "parts", "influence", "speed", "from", "time", "pace", "exaggerate", "hold"})) {
        return out;
    }
    const std::string name = c.contains("clip") && c["clip"].is_string() ? c["clip"].get<std::string>() : std::string{};
    const bool own = name.starts_with("own:") && rules.ownClips.contains(name.substr(4));
    if (!own && !rules.motions.contains(name)) {
        std::vector<std::string> has(rules.motions.begin(), rules.motions.end());
        for (const std::string& o : rules.ownClips) {
            has.push_back("own:" + o);
        }
        if (has.size() > 30) {
            has.resize(30);
        }
        r.problem(where + ".clip", fmt::format("'{}' is not a clip here; {}", shortText(name, 60),
                                               has.empty() ? std::string("there are none, add one with motion.add")
                                                           : fmt::format("there are {}", fmt::join(has, ", "))));
        return out;
    }
    out["clip"] = name;
    used.insert(name);
    if (!c.contains("at")) {
        out["at"] = 0.0;
    }
    r.numberInto(out, c, "at", where, 0.0, seconds);
    r.numberInto(out, c, "until", where, 0.0, seconds);
    const double at = out.value("at", 0.0);
    if (out.value("until", seconds) < at + 0.1) {
        r.problem(where + ".until", "is not at least 0.1 s after `at`");
    }
    if (const auto it = c.find("parts"); it != c.end()) {
        json parts = json::array();
        if (!it->is_array() || it->empty()) {
            r.problem(where + ".parts", fmt::format("is not a list of {}", fmt::join(kParts, ", ")));
        } else {
            for (const json& p : *it) {
                if (!p.is_string() || std::ranges::find(kParts, p.get<std::string>()) == kParts.end()) {
                    r.problem(where + ".parts", fmt::format("takes {}", fmt::join(kParts, ", ")));
                } else if (std::ranges::find(parts, p) == parts.end()) {
                    parts.push_back(p);
                }
            }
        }
        out["parts"] = std::move(parts);
    }
    curveInto(r, out, c, "influence", where, 0.0, seconds, 0.0, 1.0);
    curveInto(r, out, c, "time", where, 0.0, seconds, 0.0, 600.0);
    r.numberInto(out, c, "speed", where, 0.1, 5.0);
    r.numberInto(out, c, "from", where, 0.0, 600.0);
    r.flagInto(out, c, "hold", where);
    r.wordInto(out, c, "pace", where, {"path"});
    if (out.contains("pace") && !hasPath) {
        r.problem(where + ".pace", "needs a `path` to follow");
    }
    if (const auto it = c.find("exaggerate"); it != c.end() && r.object(*it, where + ".exaggerate", kParts)) {
        json more = json::object();
        for (const std::string& p : kParts) {
            r.numberInto(more, *it, p.c_str(), where + ".exaggerate", 0.0, 3.0);
        }
        out["exaggerate"] = std::move(more);
    }
    return out;
}

json layer(Reader& r, const json& l, const std::string& where, double seconds) {
    json out = json::object();
    if (!r.object(l, where, {"laugh", "breath", "tremble", "size", "hz", "every", "kind"})) {
        return out;
    }
    int kinds = 0;
    for (const char* k : {"laugh", "breath", "tremble"}) {
        if (l.contains(k)) {
            ++kinds;
            r.numbersInto(out, l, k, where, 2, 0.0, seconds);
            if (out.contains(k) && out[k][1].get<double>() < out[k][0].get<double>() + 0.1) {
                r.problem(where + "." + k, "ends less than 0.1 s after it starts");
            }
        }
    }
    if (kinds != 1) {
        r.problem(where, "is one of laugh, breath or tremble, each with [from, to] seconds");
    }
    r.numberInto(out, l, "size", where, 0.0, 4.0);
    r.numberInto(out, l, "hz", where, 1.0, 14.0);
    r.numberInto(out, l, "every", where, 0.4, 20.0);
    r.wordInto(out, l, "kind", where, {"held"});
    return out;
}

} // namespace

const std::vector<std::string>& performanceHandSpots() {
    static const std::vector<std::string> all = [] {
        std::vector<std::string> out = kTouches;
        out.insert(out.end(), kPlaces.begin(), kPlaces.end());
        return out;
    }();
    return all;
}

std::string shortText(std::string_view text, std::size_t most) {
    if (text.size() <= most) {
        return std::string(text);
    }
    while (most > 0 && (static_cast<unsigned char>(text[most]) & 0xC0) == 0x80) {
        --most;
    }
    return std::string(text.substr(0, most)) + "...";
}

CheckedPerformance checkPerformance(const json& given, const PerformanceRules& rules) {
    CheckedPerformance result;
    Reader r(result);
    json out = json::object();
    // Its size first: what follows walks all of it.
    if (given.is_object() && given.dump(-1, ' ', false, json::error_handler_t::replace).size() > kPerformanceMaxBytes) {
        r.problem("the performance", fmt::format("is more than {} KB", kPerformanceMaxBytes >> 10));
        return result;
    }
    if (!r.object(given, "the performance", {"seconds", "why", "reference", "loop", "style", "poses", "clips", "path", "layers", "loose"})) {
        return result;
    }
    const auto seconds = given.contains("seconds") ? r.number(given["seconds"], "seconds", 0.3, kPerformanceMaxSeconds) : std::nullopt;
    if (!seconds) {
        if (!given.contains("seconds")) {
            r.problem("the performance", "has no `seconds`, its length");
        }
        return result;
    }
    out["seconds"] = *seconds;
    r.textInto(out, given, "why", "the performance");
    if (!out.contains("why") && result.problems.empty()) {
        r.problem("the performance", "has no `why`: one sentence on what this character wants here and how it shows");
    }
    r.textInto(out, given, "reference", "the performance");
    r.flagInto(out, given, "loop", "the performance");
    if (const auto it = given.find("style");
        it != given.end() && r.object(*it, "style", {"size", "spine_lag", "head_lag", "hand_lag", "laugh"})) {
        json style = json::object();
        r.numberInto(style, *it, "size", "style", 0.2, 2.0);
        for (const char* k : {"spine_lag", "head_lag", "hand_lag"}) {
            r.numberInto(style, *it, k, "style", 0.0, 0.4);
        }
        if (it->contains("laugh") && r.object(it->at("laugh"), "style.laugh", {"chest", "shoulders", "head", "drop"})) {
            json laugh = json::object();
            for (const char* k : {"chest", "shoulders", "head"}) {
                r.numberInto(laugh, it->at("laugh"), k, "style.laugh", -40.0, 40.0);
            }
            r.numberInto(laugh, it->at("laugh"), "drop", "style.laugh", 0.0, 0.2);
            style["laugh"] = std::move(laugh);
        }
        out["style"] = std::move(style);
    }
    if (const json* path = r.list(given, "path", "", 60)) {
        json keys = json::array();
        double last = -1.0;
        for (std::size_t i = 0; i < path->size(); ++i) {
            const std::string where = fmt::format("path[{}]", i);
            json key = json::object();
            if (!r.object((*path)[i], where, {"at", "forward", "left", "turn"})) {
                continue;
            }
            r.numberInto(key, (*path)[i], "at", where, 0.0, *seconds);
            r.numberInto(key, (*path)[i], "forward", where, -100.0, 100.0);
            r.numberInto(key, (*path)[i], "left", where, -100.0, 100.0);
            r.numberInto(key, (*path)[i], "turn", where, -1080.0, 1080.0);
            if (!key.contains("at") || key["at"].get<double>() <= last) {
                r.problem(where + ".at", "is not after the key before it");
            } else {
                last = key["at"].get<double>();
            }
            keys.push_back(std::move(key));
        }
        if (keys.size() == 1) {
            r.problem("path", "needs two keys or more; leave it out for a character that stays where it is");
        }
        if (!keys.empty()) {
            out["path"] = std::move(keys);
        }
    }
    json poses = json::array();
    if (const json* list = r.list(given, "poses", "", kPerformanceMaxPoses)) {
        double last = -1.0;
        for (std::size_t i = 0; i < list->size(); ++i) {
            poses.push_back(pose(r, (*list)[i], fmt::format("poses[{}]", i), *seconds, last));
        }
        if (!poses.empty() && poses[0].value("at", 0.0) > 1e-6) {
            r.problem("poses[0].at", "is not 0: say how the character stands when it begins");
        }
    }
    out["poses"] = std::move(poses);
    if (const json* list = r.list(given, "clips", "", 12)) {
        json clips = json::array();
        for (std::size_t i = 0; i < list->size(); ++i) {
            clips.push_back(clip(r, (*list)[i], fmt::format("clips[{}]", i), *seconds, rules, result.clips, out.contains("path")));
        }
        out["clips"] = std::move(clips);
    }
    if (out["poses"].empty() && out.value("clips", json::array()).empty()) {
        r.problem("the performance", "has no poses and no clips");
    }
    if (const json* list = r.list(given, "layers", "", 40)) {
        json layers = json::array();
        for (std::size_t i = 0; i < list->size(); ++i) {
            layers.push_back(layer(r, (*list)[i], fmt::format("layers[{}]", i), *seconds));
        }
        out["layers"] = std::move(layers);
    }
    if (const json* list = r.list(given, "loose", "", 8)) {
        json loose = json::array();
        for (std::size_t i = 0; i < list->size(); ++i) {
            const std::string where = fmt::format("loose[{}]", i);
            json one = json::object();
            if (!r.object((*list)[i], where, {"bones", "hz", "damping"})) {
                continue;
            }
            const json bones = (*list)[i].value("bones", json());
            if (!bones.is_array() || bones.empty() || bones.size() > 16) {
                r.problem(where + ".bones", "is not a list of 1 to 16 bones, from the root of the loose part to its tip");
                continue;
            }
            for (const json& b : bones) {
                if (!b.is_string() || !rules.bones.contains(b.get<std::string>())) {
                    r.problem(where + ".bones", fmt::format("{} is not a bone of this character", shortText(b.dump(), 60)));
                }
            }
            one["bones"] = bones;
            r.numberInto(one, (*list)[i], "hz", where, 0.3, 12.0);
            r.numberInto(one, (*list)[i], "damping", where, 0.02, 1.0);
            loose.push_back(std::move(one));
        }
        out["loose"] = std::move(loose);
    }
    if (result.problems.empty()) {
        result.value = std::move(out);
    }
    return result;
}

} // namespace avgen::ai
