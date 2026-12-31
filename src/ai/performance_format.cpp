#include "ai/performance_format.hpp"

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <algorithm>
#include <cctype>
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
const std::vector<std::string> kParts{"arms", "arm.L", "arm.R", "legs", "head", "torso"};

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

json hand(Reader& r, const json& h, const std::string& where, const std::map<std::string, std::pair<double, double>>* meets) {
    json out = json::object();
    if (h.is_object() && h.contains("meet")) {
        if (r.object(h, where, {"meet", "back", "elbow", "flat"})) {
            const std::string name = h["meet"].is_string() ? h["meet"].get<std::string>() : std::string{};
            if (meets == nullptr || !meets->contains(name)) {
                r.problem(where + ".meet", fmt::format("'{}' is not a meeting this hand is in", shortText(name, 60)));
                return out;
            }
            out["meet"] = name;
            r.numberInto(out, h, "back", where, 0.0, 2.0);
            r.directionInto(out, h, "elbow", where);
            r.flagInto(out, h, "flat", where);
        }
        return out;
    }
    const bool on = h.is_object() && h.contains("on");
    if (!r.object(h, where, on ? std::vector<std::string>{"on", "fingers", "palm", "elbow", "side", "along", "flat"}
                               : std::vector<std::string>{"at", "place", "anchor", "fingers", "palm", "elbow", "flat"})) {
        return out;
    }
    if (on) {
        r.wordInto(out, h, "on", where, performanceHandSpots());
        r.wordInto(out, h, "side", where, {"L", "R"});
        if (h.contains("along")) {
            if (h["on"] != "thigh" && h["on"] != "knee") {
                r.problem(where + ".along", "is how far up the thigh a hand lies, for `on` \"thigh\" or \"knee\"");
            }
            r.numberInto(out, h, "along", where, 0.0, 1.0);
        }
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
    r.flagInto(out, h, "flat", where);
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

json pose(Reader& r, const json& p, const std::string& where, double seconds, double& last, const PerformanceRules& rules) {
    json out = json::object();
    if (!r.object(p, where, {"at", "say", "takes", "lead", "strike", "hips", "hips_turn", "spine", "head", "shoulders", "weight", "hands",
                             "curl", "feet", "look", "face", "face_takes", "body"})) {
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
    r.numberInto(out, p, "body", where, 0.0, 1.0);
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
    bothSides(r, out, p, "hands", where, [&](const json& v, const std::string& w) {
        const auto it = rules.meets.find(w.substr(w.size() - 1));
        return hand(r, v, w, it == rules.meets.end() ? nullptr : &it->second);
    });
    if (const auto it = p.find("look"); it != p.end()) {
        if (it->is_string()) {
            const auto look = it->get<std::string>();
            const std::string who = look.substr(0, look.find('.'));
            const std::string part = look.size() > who.size() ? look.substr(who.size()) : std::string{};
            if (look != "ahead" && (!rules.others.contains(who) || (!part.empty() && part != ".hand.L" && part != ".hand.R"))) {
                r.problem(where + ".look", fmt::format("'{}' is not \"ahead\", a place [left, forward, up], or somebody on the same stage{}, with .hand.L or .hand.R "
                                                       "for a hand", shortText(look, 60),
                                                       rules.others.empty() ? std::string(" (nobody is)") : fmt::format(" ({})", fmt::join(rules.others, ", "))));
            } else {
                out["look"] = look;
            }
        } else if (auto place = r.numbers(*it, where + ".look", 3, -100.0, 100.0)) {
            out["look"] = std::move(*place);
        }
    }
    r.numberInto(out, p, "face_takes", where, 0.03, 5.0);
    if (const auto it = p.find("face"); it != p.end()) {
        if (!it->is_object() || it->size() > 40) {
            r.problem(where + ".face", "is not an object of the face's shapes and how much of each, 0 to 1");
        } else {
            json face = json::object();
            for (const auto& [shape, v] : it->items()) {
                if (!rules.shapes.contains(shape)) {
                    r.problem(where + ".face", fmt::format("'{}' is not a shape of this character's face; {}", shortText(shape, 60),
                                                           rules.shapes.empty() ? std::string("it has none")
                                                                                : fmt::format("it has {}", fmt::join(rules.shapes, ", "))));
                } else if (const auto x = r.number(v, where + ".face." + shape, 0.0, 1.0)) {
                    face[shape] = *x;
                }
            }
            out["face"] = std::move(face);
        }
    }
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
    if (!r.object(c, where, {"clip", "at", "until", "parts", "influence", "speed", "from", "time", "pace", "smooth", "clear", "ground", "exaggerate", "hold",
                               "filmed", "wrists", "loop", "air"})) {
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
    r.flagInto(out, c, "clear", where);
    r.flagInto(out, c, "ground", where);
    r.flagInto(out, c, "filmed", where);
    r.numberInto(out, c, "wrists", where, 20.0, 90.0);
    r.numberInto(out, c, "loop", where, 0.1, 2.0);
    if (out.contains("loop")) {
        for (const char* k : {"time", "pace", "hold"}) {
            if (c.contains(k)) {
                r.problem(where + ".loop", fmt::format("does not go with `{}`: cut the clip with `from` and `until`", k));
            }
        }
        const double over = out["loop"].is_number() ? out["loop"].get<double>() : 0.0;
        const double speed = out.contains("speed") && out["speed"].is_number() ? out["speed"].get<double>() : 1.0;
        const double from = out.contains("from") && out["from"].is_number() ? out["from"].get<double>() : 0.0;
        if (from + 1.0e-6 < over * speed) {
            r.problem(where + ".loop", fmt::format("needs that much of the clip before its first frame, to end on: begin with `from` at {:.2f} or later", over * speed));
        }
        if (out.value("until", seconds) - at < 2.0 * over) {
            r.problem(where + ".loop", "is more than half of the stretch it closes");
        }
    }
    if (const auto it = c.find("air"); it != c.end()) {
        json spans = json::array();
        double last = at;
        const std::string here = where + ".air";
        if (!it->is_array() || it->empty() || it->size() > 12) {
            r.problem(here, "is a list of [second it leaves the ground, second it lands, how high], at most 12");
        } else {
            for (const json& s : *it) {
                const bool three = s.is_array() && s.size() == 3 && std::ranges::all_of(s, [](const json& v) { return v.is_number() && std::isfinite(v.get<double>()); });
                if (!three || s[0].get<double>() + 1.0e-6 < last || s[1].get<double>() < s[0].get<double>() + 0.1 || s[1].get<double>() > out.value("until", seconds) + 1.0e-6 ||
                    s[2].get<double>() < 0.02 || s[2].get<double>() > 1.0) {
                    r.problem(here, "takes [second it leaves the ground, second it lands, how high]: seconds inside the clip's stretch, one jump after the other and 0.1 s at least, 0.02 to 1 high");
                    break;
                }
                last = s[1].get<double>();
                spans.push_back(s);
            }
        }
        out["air"] = std::move(spans);
    }
    r.wordInto(out, c, "pace", where, {"path"});
    if (out.contains("pace") && !hasPath) {
        r.problem(where + ".pace", "needs a `path` to follow");
    }
    if (const auto it = c.find("smooth"); it != c.end() && it->is_object()) {
        json calm = json::object();
        if (r.object(*it, where + ".smooth", kParts)) {
            for (const std::string& p : kParts) {
                r.numberInto(calm, *it, p.c_str(), where + ".smooth", 1.0, 14.0);
            }
        }
        out["smooth"] = std::move(calm);
    } else {
        r.numberInto(out, c, "smooth", where, 1.0, 14.0);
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

namespace {
bool plainWord(const std::string& name) {
    return !name.empty() && name.size() <= 64 && std::ranges::all_of(name, [](unsigned char c) { return std::isalnum(c) != 0 || c == '_' || c == '-'; });
}
} // namespace

CheckedStage checkStage(const json& place, const json& meets, const json& things, const std::set<std::string>& cast, double seconds) {
    CheckedPerformance problems;
    Reader r(problems);
    CheckedStage out;
    const std::vector<std::string> names(cast.begin(), cast.end());
    if (r.object(place, "place", names)) {
        for (const std::string& who : names) {
            const std::string where = "place." + who;
            json one{{"at", json::array({0.0, 0.0})}, {"heading", 0.0}, {"scale", 1.0}};
            if (!place.contains(who)) {
                r.problem("place", fmt::format("does not say where {} stands", who));
            } else if (r.object(place[who], where, {"at", "heading", "scale"})) {
                r.numbersInto(one, place[who], "at", where, 2, -100.0, 100.0);
                r.numberInto(one, place[who], "heading", where, -360.0, 360.0);
                r.numberInto(one, place[who], "scale", where, 1.0e-3, 1.0e3);
            }
            out.place[who] = std::move(one);
        }
    }
    if (!things.is_null() && (!things.is_object() || things.size() > 8)) {
        r.problem("things", "is not an object of at most 8 boxes by name");
    } else if (things.is_object()) {
        for (const auto& [name, t] : things.items()) {
            const std::string where = "things." + shortText(name, 40);
            json one{{"at", json::array({0.0, 0.0})}, {"up", 0.0}, {"heading", 0.0}};
            if (!plainWord(name) || cast.contains(name)) {
                r.problem("things", fmt::format("'{}' is not a plain name, or is one of the cast", shortText(name, 40)));
                continue;
            }
            if (!r.object(t, where, {"at", "size", "up", "heading", "gives"})) {
                continue;
            }
            if (!t.contains("size")) {
                r.problem(where, "has no `size`");
            }
            r.numbersInto(one, t, "at", where, 2, -100.0, 100.0);
            r.numbersInto(one, t, "size", where, 3, 0.01, 100.0);
            r.numberInto(one, t, "up", where, -10.0, 100.0);
            r.numberInto(one, t, "heading", where, -360.0, 360.0);
            if (t.contains("gives") && r.object(t["gives"], where + ".gives", {"from", "to", "by"})) { // it is caught, and carried on a little (ADR-3257)
                json gives = json::object();
                r.numberInto(gives, t["gives"], "from", where + ".gives", 0.0, seconds);
                r.numberInto(gives, t["gives"], "to", where + ".gives", 0.0, seconds);
                r.numbersInto(gives, t["gives"], "by", where + ".gives", 3, -2.0, 2.0);
                if (gives.size() != 3) {
                    r.problem(where + ".gives", "needs `from`, `to` and `by`");
                } else if (gives["to"].get<double>() - gives["from"].get<double>() < 0.0999) {
                    r.problem(where + ".gives", "lasts under 0.1 s: that is a stop, not giving with the weight");
                } else {
                    one["gives"] = std::move(gives);
                }
            }
            out.things[name] = std::move(one);
        }
    }
    if (!meets.is_null() && !meets.is_object()) {
        r.problem("meets", "is not an object of meetings by name");
    } else if (meets.is_object() && meets.size() > 20) {
        r.problem("meets", "holds more than 20");
    } else if (meets.is_object()) {
        for (const auto& [name, m] : meets.items()) {
            const std::string where = "meets." + shortText(name, 40);
            json one = json::object();
            if (!plainWord(name)) {
                r.problem("meets", fmt::format("'{}' is not a plain name", shortText(name, 40)));
                continue;
            }
            if (!r.object(m, where, {"from", "to", "hands", "point", "push", "normal", "fingers"})) {
                continue;
            }
            for (const char* k : {"from", "to", "hands", "point", "normal"}) {
                if (!m.contains(k)) {
                    r.problem(where, fmt::format("has no `{}`", k));
                }
            }
            r.numberInto(one, m, "from", where, 0.0, seconds);
            r.numberInto(one, m, "to", where, 0.0, seconds);
            if (one.contains("from") && one.contains("to") && one["to"].get<double>() - one["from"].get<double>() < 0.0999) {
                r.problem(where, "lasts under 0.1 s: nobody would see it");
            }
            r.numbersInto(one, m, "point", where, 3, -100.0, 100.0);
            r.numbersInto(one, m, "push", where, 3, -2.0, 2.0);
            r.directionInto(one, m, "normal", where);
            r.directionInto(one, m, "fingers", where);
            if (one.contains("normal") && parallel(one["normal"], one.contains("fingers") ? one["fingers"] : json::array({0.0, 1.0, 0.0}))) {
                r.problem(where, "`normal` and `fingers` point along the same line; the palm looks across the fingers");
            }
            json hands = json::array();
            for (const json& h : m.contains("hands") && m["hands"].is_array() ? m["hands"] : json::array()) {
                const std::string hand = h.is_string() ? h.get<std::string>() : std::string{};
                if (hands.size() == 1 && out.things.contains(hand)) { // the other side is a thing, which has no hands
                    hands.push_back(json::array({hand, ""}));
                    continue;
                }
                if (hand.size() < 3 || !cast.contains(hand.substr(0, hand.size() - 2)) || (!hand.ends_with(".L") && !hand.ends_with(".R"))) {
                    r.problem(where + ".hands", fmt::format("'{}' is not one of the cast with .L or .R", shortText(hand, 60)));
                    continue;
                }
                hands.push_back(json::array({hand.substr(0, hand.size() - 2), hand.substr(hand.size() - 1)}));
            }
            if (hands.size() != 2 || hands[0][0] == hands[1][0]) {
                r.problem(where + ".hands", "is not two hands of two characters, [\"one.R\", \"two.L\"], or a hand and one of `things`, [\"one.R\", \"wall\"]");
            }
            one["hands"] = std::move(hands);
            out.meets[name] = std::move(one);
        }
    }
    out.problems = std::move(problems.problems);
    return out;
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
    if (!r.object(given, "the performance", {"seconds", "why", "reference", "loop", "style", "poses", "clips", "path", "layers", "loose", "clear"})) {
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
    r.flagInto(out, given, "clear", "the performance");
    if (const auto it = given.find("style");
        it != given.end() && r.object(*it, "style", {"size", "spine_lag", "head_lag", "hand_lag", "laugh", "body"})) {
        json style = json::object();
        r.numberInto(style, *it, "size", "style", 0.2, 2.0);
        r.numberInto(style, *it, "body", "style", 0.0, 1.0);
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
            poses.push_back(pose(r, (*list)[i], fmt::format("poses[{}]", i), *seconds, last, rules));
        }
        if (!poses.empty() && poses[0].value("at", 0.0) > 1e-6) {
            r.problem("poses[0].at", "is not 0: say how the character stands when it begins");
        }
    }
    // A hand that meets another is there for the whole of it: a pose as it begins and a pose as it ends say so.
    for (const auto& [side, names] : rules.meets) {
        for (const auto& [name, span] : names) {
            const auto touches = [&](double at) {
                return std::ranges::any_of(poses, [&](const json& p) {
                    const json h = p.value("hands", json::object()).value(side, json::object());
                    return std::abs(p.value("at", -1.0) - at) < 1.0e-3 && h.value("meet", std::string{}) == name && h.value("back", 0.0) == 0.0;
                });
            };
            if (!touches(span.first) || !touches(span.second)) {
                r.problem("poses", fmt::format("the {} hand is in the meeting '{}': give it {{\"meet\": \"{}\"}} in a pose at {} s, where it begins, and in one at {} s, where it ends",
                                               side == "L" ? "left" : "right", name, name, span.first, span.second));
            }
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
