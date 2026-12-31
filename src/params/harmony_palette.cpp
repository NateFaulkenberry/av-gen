#include "params/harmony_palette.hpp"

#include "core/color.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <optional>

namespace avgen::params {

using nlohmann::json;

namespace {

// ---- the built-in wheels -------------------------------------------------------------------------------------------

constexpr std::array kBuiltIn{
    BuiltInWheel{"semitones", "Rainbow by semitone", "the hues in the order of the keys: neighbours on the keyboard look alike"},
    BuiltInWheel{"fifths", "Rainbow by fifths", "the hues round the circle of fifths: chords that follow each other look alike"},
    BuiltInWheel{"cool", "Cool", "greens, blues and violets"},
    BuiltInWheel{"warm", "Warm", "reds, oranges and golds"},
    BuiltInWheel{"mono", "One blue", "one hue; the notes differ in lightness"},
};

// The nearest colour with this lightness and hue that a screen has: chroma is given up, never the hue.
glm::vec3 fromLch(float lightness, float chroma, float degrees) {
    const float h = degrees * std::numbers::pi_v<float> / 180.0f;
    glm::vec3 rgb(0.0f);
    for (int i = 0; i <= 20; ++i) {
        const float c = chroma * (1.0f - static_cast<float>(i) / 20.0f);
        rgb = Palette::fromOklab({lightness, c * std::cos(h), c * std::sin(h)});
        if (std::min({rgb.r, rgb.g, rgb.b}) >= 0.0f && std::max({rgb.r, rgb.g, rgb.b}) <= 1.0f) {
            break;
        }
    }
    return glm::clamp(rgb, glm::vec3(0.0f), glm::vec3(1.0f));
}

// ---- reading -------------------------------------------------------------------------------------------------------

std::optional<glm::vec3> readColor(const json& a) {
    if (a.is_string()) {
        const std::string s = a.get<std::string>();
        if (s.size() != 7 || s[0] != '#' || s.find_first_not_of("0123456789abcdefABCDEF", 1) != std::string::npos) {
            return std::nullopt;
        }
        const long v = std::strtol(s.c_str() + 1, nullptr, 16);
        return color::srgbToLinear(glm::vec3(static_cast<float>(v >> 16 & 0xFF), static_cast<float>(v >> 8 & 0xFF),
                                            static_cast<float>(v & 0xFF)) /
                                  255.0f);
    }
    if (!a.is_array() || a.size() != 3 || !std::all_of(a.begin(), a.end(), [](const json& v) { return v.is_number(); })) {
        return std::nullopt;
    }
    const glm::vec3 c(a[0].get<float>(), a[1].get<float>(), a[2].get<float>());
    if (!std::isfinite(c.r + c.g + c.b) || std::min({c.r, c.g, c.b}) < 0.0f) {
        return std::nullopt;
    }
    return c;
}

json colorJson(const glm::vec3& c) { return {c.r, c.g, c.b}; }

Result<void> readNumber(const json& j, const char* key, float& into, float low, float high) {
    if (!j.contains(key)) {
        return {};
    }
    if (!j[key].is_number()) {
        return fail("harmony: '{}' must be a number", key);
    }
    const float v = j[key].get<float>();
    if (!(v >= low && v <= high)) {
        return fail("harmony: '{}' must be from {} to {}", key, low, high);
    }
    into = v;
    return {};
}

ParamDesc<float> desc(const char* leaf, float def, float top, float softTop, const char* label) {
    ParamDesc<float> d;
    d.path = std::string("harmony/") + leaf;
    d.defaultValue = def;
    d.hardMin = 0.0f;
    d.hardMax = top;
    d.softMin = 0.0f;
    d.softMax = softTop;
    d.label = label;
    d.group = "harmony";
    return d;
}

std::size_t index(HarmonyColor c) { return static_cast<std::size_t>(c); }

} // namespace

std::span<const BuiltInWheel> builtInWheels() { return kBuiltIn; }

std::optional<HarmonyWheel> builtInWheel(std::string_view id) {
    const auto it = std::find_if(kBuiltIn.begin(), kBuiltIn.end(), [&](const BuiltInWheel& w) { return id == w.id; });
    if (it == kBuiltIn.end()) {
        return std::nullopt;
    }
    HarmonyWheel w{.name = it->name, .builtIn = it->id, .colors = {}};
    for (int k = 0; k < 12; ++k) {
        const auto key = static_cast<float>(k);
        const auto fifth = static_cast<float>(k * 7 % 12); // steps round the circle of fifths from C
        const float round = fifth / 12.0f * 2.0f * std::numbers::pi_v<float>;
        glm::vec3& c = w.colors[static_cast<std::size_t>(k)];
        if (id == "semitones") {
            c = fromLch(0.72f, 0.17f, 25.0f + 30.0f * key);
        } else if (id == "fifths") {
            c = fromLch(0.72f, 0.17f, 25.0f + 30.0f * fifth);
        } else if (id == "cool") {
            c = fromLch(0.68f + 0.12f * std::cos(round), 0.15f, 228.0f + 68.0f * std::sin(round));
        } else if (id == "warm") {
            c = fromLch(0.68f + 0.12f * std::cos(round), 0.17f, 55.0f + 45.0f * std::sin(round));
        } else {
            c = fromLch(0.40f + 0.05f * fifth, 0.07f, 250.0f);
        }
    }
    return w;
}

// ---- the chord and its colours ---------------------------------------------------------------------------------------

std::array<glm::vec3, 3> HarmonyPalette::colorsOf(const sonic::Chord& chord) const {
    const HarmonyWheel& w = wheels[static_cast<std::size_t>(wheelNow())];
    const int root = std::max(chord.root, 0);
    const auto lab = [&](int interval) {
        return Palette::toOklab(glm::max(w.colors[static_cast<std::size_t>((root + interval) % 12)], glm::vec3(0.0f)));
    };
    return {lab(0), lab(chord.third), lab(chord.fifth)};
}

glm::vec3 HarmonyPalette::labNow(std::size_t i) const {
    if (state_.duration <= 0.0f) {
        return state_.to[i];
    }
    const float x = std::clamp(static_cast<float>((state_.clock - state_.start) / static_cast<double>(state_.duration)), 0.0f, 1.0f);
    return glm::mix(state_.from[i], state_.to[i], x * x * (3.0f - 2.0f * x));
}

glm::vec3 HarmonyPalette::color(HarmonyColor which) const {
    return glm::max(Palette::fromOklab(labNow(index(which))), glm::vec3(0.0f));
}

void HarmonyPalette::blend(const std::array<glm::vec3, 3>& to, float seconds) {
    const std::array<glm::vec3, 3> now{labNow(0), labNow(1), labNow(2)}; // from wherever they stand: nothing jumps
    state_.from = now;
    state_.to = to;
    state_.start = state_.clock;
    state_.duration = std::max(seconds, 0.0f);
}

void HarmonyPalette::step(double dt, const sonic::HeldNotes& held, const ReadControl& read) {
    if (empty()) {
        return;
    }
    const auto control = [&](const Parameter<float>* p, float def) {
        const float v = p == nullptr ? def : (read ? read(*p) : p->value());
        return std::isfinite(v) ? v : def;
    };
    HarmonyState& s = state_;
    s.changed = false;
    s.clock += std::max(dt, 0.0);

    const int last = static_cast<int>(wheels.size()) - 1;
    const int want = std::clamp(static_cast<int>(std::lround(control(wheelParam_, static_cast<float>(wheel)))), 0, last);
    const auto shown = [&] {
        return s.resting ? std::array{Palette::toOklab(rest[0]), Palette::toOklab(rest[1]), Palette::toOklab(rest[2])}
                         : colorsOf(s.chord);
    };
    if (s.wheel < 0) {
        s.wheel = want;
        s.resting = rests; // nothing has been played
        s.to = shown();
        s.duration = 0.0f;
    } else if (s.wheel != want) {
        s.wheel = want;
        if (!s.resting) {
            blend(shown(), control(wheelTransitionParam_, wheelTransition));
        }
    }

    if (control(lockParam_, lock ? 1.0f : 0.0f) > 0.5f) {
        s.held = 0; // unlocked, it listens to what is held then
        s.heardTaken = true;
        s.waiting = {};
        s.lastHeld = s.clock;
        return;
    }
    const float seconds = control(transitionParam_, transition);
    listen(held, std::max(control(holdParam_, hold), 0.0f), seconds);
    if (rests && !s.resting && s.held == 0 && s.waiting.root < 0 && s.chord.root >= 0 &&
        s.clock - s.lastHeld >= static_cast<double>(control(idleAfterParam_, idleAfter))) {
        s.resting = true;
        blend(shown(), seconds);
    }
}

void HarmonyPalette::continueFrom(const HarmonyState& state) {
    if (empty() || state.wheel < 0) {
        return;
    }
    state_ = state;
    state_.wheel = std::min(state_.wheel, static_cast<int>(wheels.size()) - 1);
    state_.resting = state_.resting && rests;
    state_.to = state_.resting ? std::array{Palette::toOklab(rest[0]), Palette::toOklab(rest[1]), Palette::toOklab(rest[2])}
                               : colorsOf(state_.chord);
    state_.duration = 0.0f;
}

void HarmonyPalette::listen(const sonic::HeldNotes& held, double holdSeconds, float blendSeconds) {
    HarmonyState& s = state_;
    const unsigned now = held.mask();
    const auto alone = [](unsigned mask) { return (mask & (mask - 1u)) == 0; };
    constexpr double kEdge = 1e-6; // a step lands on the instant or a rounding short of it
    if (now != s.held) {
        if (now == 0) {
            // A stab shorter than it takes to settle still counts, but not each note of a run.
            if (!s.heardTaken && s.heardAdded && (!alone(s.held) || s.heardFresh)) {
                s.waiting = s.heard;
            }
        } else {
            const bool follows = s.held != 0;
            sonic::Chord before = follows ? s.heard : s.chord;
            if (!follows) {
                before.third = 4; // after a silence only the root is remembered
                before.fifth = 7;
            }
            s.heard = findChord(held, before);
            s.heardAdded = (now & ~s.held) != 0;
            s.heardFresh = !follows && s.clock - s.lastHeld >= 0.3;
            s.heardSince = s.clock;
            s.heardTaken = false;
        }
        s.held = now;
    }
    if (now != 0) {
        s.lastHeld = s.clock;
        const double needed = !s.heardAdded ? kReleaseSeconds : alone(now) ? kAloneSeconds : kChordSeconds;
        if (!s.heardTaken && s.clock - s.heardSince >= needed - kEdge) {
            s.heardTaken = true;
            s.waiting = s.heard;
        }
    }
    if (s.waiting.root < 0) {
        return;
    }
    if (!s.resting && s.waiting.sameNotes(s.chord)) {
        s.chord.confidence = s.waiting.confidence;
        s.waiting = {};
        return;
    }
    if (s.resting || s.clock - s.lastChange >= holdSeconds - kEdge) {
        s.chord = s.waiting;
        s.waiting = {};
        s.lastChange = s.clock;
        s.resting = false;
        s.changed = true;
        blend(colorsOf(s.chord), blendSeconds);
    }
}

// ---- into the look -----------------------------------------------------------------------------------------------------

void HarmonyPalette::attach(ParameterSet& params) {
    const float top = std::max(1.0f, static_cast<float>(wheels.size()) - 1.0f);
    wheelParam_ = &params.add(desc("wheel", static_cast<float>(wheel), top, top, "Wheel"));
    wheelTransitionParam_ = &params.add(desc("wheelTransition", wheelTransition, 600.0f, 10.0f, "Wheel change time"));
    transitionParam_ = &params.add(desc("transition", transition, 60.0f, 5.0f, "Chord change time"));
    holdParam_ = &params.add(desc("hold", hold, 600.0f, 5.0f, "Least time between changes"));
    lockParam_ = &params.add(desc("lock", lock ? 1.0f : 0.0f, 1.0f, 1.0f, "Lock"));
    idleAfterParam_ = &params.add(desc("idleAfter", idleAfter, 3600.0f, 30.0f, "Rest after"));
    for (std::size_t i = 0; i < out_.size(); ++i) {
        ParamDesc<glm::vec3> d;
        d.path = std::string("harmony/") + kHarmonyColorNames[i];
        d.hardMin = glm::vec3(0.0f);
        d.hardMax = glm::vec3(1000.0f);
        d.softMin = glm::vec3(0.0f);
        d.softMax = glm::vec3(1.0f);
        d.group = "harmony";
        d.isColor = true;
        d.flags = {.exposed = false, .modulatable = false, .serialized = false}; // what comes out, not a control
        out_[i] = &params.add(d);
    }
}

void HarmonyPalette::detach(ParameterSet& params) {
    for (const char* leaf : {"wheel", "wheelTransition", "transition", "hold", "lock", "idleAfter", "root", "third", "fifth"}) {
        params.remove(std::string("harmony/") + leaf);
    }
    forgetParameters();
}

void HarmonyPalette::forgetParameters() {
    wheelParam_ = wheelTransitionParam_ = transitionParam_ = holdParam_ = lockParam_ = idleAfterParam_ = nullptr;
    out_ = {};
}

std::map<std::string, glm::vec3> HarmonyPalette::roleColors() const {
    std::map<std::string, glm::vec3> out;
    for (const HarmonyBinding& b : bindings) {
        if (b.target.starts_with(kPaletteRoleTarget)) {
            out[b.target.substr(kPaletteRoleTarget.size())] = color(b.color) * b.gain;
        }
    }
    return out;
}

std::vector<std::string> HarmonyPalette::targets(const Palette& palette) const {
    std::vector<std::string> out{"harmony/root", "harmony/third", "harmony/fifth"};
    for (const HarmonyBinding& b : bindings) {
        if (!b.target.starts_with(kPaletteRoleTarget)) {
            out.push_back(b.target);
            continue;
        }
        const std::string_view role = std::string_view(b.target).substr(kPaletteRoleTarget.size());
        for (const PaletteBinding& p : palette.bindings) {
            if (p.role == role) {
                out.push_back(p.target);
            }
        }
    }
    return out;
}

void HarmonyPalette::apply(ParameterSet& params) {
    if (empty()) {
        return;
    }
    const std::array<glm::vec3, 3> now{color(HarmonyColor::Root), color(HarmonyColor::Third), color(HarmonyColor::Fifth)};
    for (std::size_t i = 0; i < out_.size(); ++i) {
        for (std::size_t c = 0; out_[i] != nullptr && c < 3; ++c) {
            out_[i]->setFinalComponent(c, now[i][static_cast<glm::length_t>(c)]);
        }
    }
    for (const HarmonyBinding& b : bindings) {
        if (b.target.starts_with(kPaletteRoleTarget)) {
            continue; // the palette writes it
        }
        IParameter* target = params.find(b.target);
        if (target == nullptr) {
            if (std::find(unresolved_.begin(), unresolved_.end(), b.target) == unresolved_.end()) {
                unresolved_.push_back(b.target);
            }
            continue;
        }
        writePaletteColor(*target, now[index(b.color)] * b.gain, b.component, b.mode);
    }
}

namespace {

const std::array<std::string, 9>& colorSignals() {
    static const std::array<std::string, 9> names = [] {
        std::array<std::string, 9> out;
        for (std::size_t i = 0; i < 9; ++i) {
            out[i] = std::string("harmony.") + kHarmonyColorNames[i / 3] + "." + std::string("rgb")[i % 3];
        }
        return out;
    }();
    return names;
}

} // namespace

void HarmonyPalette::declare(signals::SignalBus& bus) {
    bus.setLabel(bus.declare("chord.root", 0.0f, 11.0f), "the chord's root (C 0 to B 11)");
    bus.setLabel(bus.declare("chord.minor"), "the chord is minor");
    bus.setLabel(bus.declare("chord.confidence"), "how clearly the notes make a chord");
    bus.setLabel(bus.declare("chord.change", 0.0f, 1.0f, true), "another chord");
    for (std::size_t i = 0; i < 9; ++i) {
        bus.setLabel(bus.declare(colorSignals()[i]), std::string("the ") + kHarmonyColorNames[i / 3] + "'s colour, " +
                                                         std::array{"red", "green", "blue"}[i % 3]);
    }
}

void HarmonyPalette::publish(signals::SignalBus& bus) const {
    const auto root = bus.find("chord.root");
    const auto change = bus.find("chord.change");
    if (!root || !change) {
        return;
    }
    const bool any = !empty() && state_.chord.root >= 0;
    bus.set(*root, any ? static_cast<float>(state_.chord.root) : 0.0f);
    bus.set(*bus.find("chord.minor"), any && state_.chord.minor() ? 1.0f : 0.0f);
    bus.set(*bus.find("chord.confidence"), any && !state_.resting ? state_.chord.confidence : 0.0f);
    bus.setEvent(*change, any && state_.changed, 1.0f);
    for (std::size_t i = 0; i < 9; ++i) {
        const glm::vec3 c = empty() || state_.wheel < 0 ? glm::vec3(0.0f) : color(static_cast<HarmonyColor>(i / 3));
        bus.set(*bus.find(colorSignals()[i]), c[static_cast<glm::length_t>(i % 3)]);
    }
}

// ---- JSON --------------------------------------------------------------------------------------------------------------

json HarmonyPalette::toJson() const {
    const auto base = [](const Parameter<float>* p, float def) { return p != nullptr ? p->base() : def; };
    json j;
    j["source"] = source;
    json list = json::array();
    for (const HarmonyWheel& w : wheels) {
        json o{{"name", w.name}};
        if (!w.builtIn.empty()) {
            o["builtIn"] = w.builtIn;
        } else {
            json colors = json::array();
            for (const glm::vec3& c : w.colors) {
                colors.push_back(colorJson(c));
            }
            o["colors"] = std::move(colors);
        }
        list.push_back(std::move(o));
    }
    j["wheels"] = std::move(list);
    j["wheel"] = static_cast<int>(std::lround(base(wheelParam_, static_cast<float>(wheel))));
    j["wheelTransition"] = base(wheelTransitionParam_, wheelTransition);
    j["transition"] = base(transitionParam_, transition);
    j["hold"] = base(holdParam_, hold);
    j["lock"] = base(lockParam_, lock ? 1.0f : 0.0f) > 0.5f;
    j["idle"] = rests ? "rest" : "keep";
    j["idleAfter"] = base(idleAfterParam_, idleAfter);
    if (rests) {
        j["rest"] = {colorJson(rest[0]), colorJson(rest[1]), colorJson(rest[2])};
    }
    json bs = json::array();
    for (const HarmonyBinding& b : bindings) {
        json o{{"color", kHarmonyColorNames[index(b.color)]}, {"target", b.target}};
        if (b.component >= 0) {
            o["component"] = b.component;
        }
        if (b.gain != 1.0f) {
            o["gain"] = b.gain;
        }
        if (b.mode == PaletteMode::Multiply) {
            o["mode"] = "multiply";
        }
        bs.push_back(std::move(o));
    }
    j["bindings"] = std::move(bs);
    return j;
}

Result<HarmonyPalette> HarmonyPalette::fromJson(const json& j) {
    if (!j.is_object()) {
        return fail("harmony: must be an object");
    }
    HarmonyPalette p;
    if (j.contains("source")) {
        if (!j["source"].is_string() || j["source"] != "notes") {
            return fail("harmony: 'source' must be \"notes\": the keyboard, or the project's notes file");
        }
    }
    if (!j.contains("wheels") || !j["wheels"].is_array() || j["wheels"].empty() || j["wheels"].size() > 64) {
        return fail("harmony: 'wheels' must be an array of 1 to 64 wheels");
    }
    for (const json& wj : j["wheels"]) {
        const std::size_t n = p.wheels.size();
        if (!wj.is_object() || (wj.contains("name") && !wj["name"].is_string())) {
            return fail("harmony: wheel {} must be an object with a 'name'", n);
        }
        HarmonyWheel w;
        if (wj.contains("builtIn")) {
            const auto made = wj["builtIn"].is_string() ? builtInWheel(wj["builtIn"].get<std::string>()) : std::nullopt;
            if (!made) {
                std::string ids;
                for (const BuiltInWheel& b : kBuiltIn) {
                    ids += (ids.empty() ? "" : ", ") + std::string(b.id);
                }
                return fail("harmony: wheel {}: 'builtIn' must be one of {}", n, ids);
            }
            if (wj.contains("colors")) {
                return fail("harmony: wheel {} has both 'builtIn' and 'colors': give one", n);
            }
            w = *made;
        } else {
            if (!wj.contains("colors") || !wj["colors"].is_array() || wj["colors"].size() != 12) {
                return fail("harmony: wheel {} needs 'colors', twelve of them, C first, or 'builtIn'", n);
            }
            for (std::size_t k = 0; k < 12; ++k) {
                const auto c = readColor(wj["colors"][k]);
                if (!c) {
                    return fail("harmony: wheel {}: colour {} must be [r, g, b] (linear, 0 or more) or \"#rrggbb\"", n, k);
                }
                w.colors[k] = *c;
            }
            w.name = "Wheel " + std::to_string(n + 1);
        }
        w.name = wj.value("name", w.name);
        p.wheels.push_back(std::move(w));
    }
    float at = 0.0f;
    if (auto r = readNumber(j, "wheel", at, 0.0f, static_cast<float>(p.wheels.size() - 1)); !r) {
        return std::unexpected(r.error());
    }
    p.wheel = static_cast<int>(std::lround(at));
    for (const auto& [key, into, high] : {std::tuple{"wheelTransition", &p.wheelTransition, 600.0f},
                                          std::tuple{"transition", &p.transition, 60.0f}, std::tuple{"hold", &p.hold, 600.0f},
                                          std::tuple{"idleAfter", &p.idleAfter, 3600.0f}}) {
        if (auto r = readNumber(j, key, *into, 0.0f, high); !r) {
            return std::unexpected(r.error());
        }
    }
    if (j.contains("lock")) {
        if (!j["lock"].is_boolean()) {
            return fail("harmony: 'lock' must be true or false");
        }
        p.lock = j["lock"].get<bool>();
    }
    if (j.contains("idle")) {
        if (j["idle"] != "keep" && j["idle"] != "rest") {
            return fail("harmony: 'idle' must be \"keep\" or \"rest\"");
        }
        p.rests = j["idle"] == "rest";
    }
    if (j.contains("rest")) {
        if (!j["rest"].is_array() || j["rest"].size() != 3) {
            return fail("harmony: 'rest' must be three colours: root, third and fifth");
        }
        for (std::size_t i = 0; i < 3; ++i) {
            const auto c = readColor(j["rest"][i]);
            if (!c) {
                return fail("harmony: 'rest' colour {} must be [r, g, b] (linear, 0 or more) or \"#rrggbb\"", i);
            }
            p.rest[i] = *c;
        }
    } else if (p.rests) {
        return fail("harmony: \"idle\": \"rest\" needs 'rest', three colours to go back to");
    }
    if (j.contains("bindings")) {
        if (!j["bindings"].is_array() || j["bindings"].size() > 256) {
            return fail("harmony: 'bindings' must be an array of at most 256");
        }
        for (const json& bj : j["bindings"]) {
            if (!bj.is_object() || !bj.contains("target") || !bj["target"].is_string() ||
                bj["target"].get<std::string>().empty()) {
                return fail("harmony: every binding needs a 'target', a parameter's path");
            }
            HarmonyBinding b;
            b.target = bj["target"].get<std::string>();
            const auto which = std::find_if(kHarmonyColorNames.begin(), kHarmonyColorNames.end(), [&](const char* name) {
                return bj.contains("color") && bj["color"].is_string() && bj["color"].get<std::string>() == name;
            });
            if (which == kHarmonyColorNames.end()) {
                return fail("harmony: the binding to '{}' needs a 'color': root, third or fifth", b.target);
            }
            b.color = static_cast<HarmonyColor>(which - kHarmonyColorNames.begin());
            if (b.target.starts_with("harmony/")) {
                return fail("harmony: '{}' is the harmony's own and cannot be a target", b.target);
            }
            if ((bj.contains("component") && !bj["component"].is_number_integer()) ||
                (bj.contains("gain") && !bj["gain"].is_number())) {
                return fail("harmony: the binding to '{}': 'component' and 'gain' must be numbers", b.target);
            }
            b.component = bj.value("component", -1);
            b.gain = bj.value("gain", 1.0f);
            const json mode = bj.value("mode", json("replace"));
            if (mode != "replace" && mode != "multiply") {
                return fail("harmony: the binding to '{}': 'mode' must be replace or multiply", b.target);
            }
            b.mode = mode == "multiply" ? PaletteMode::Multiply : PaletteMode::Replace;
            p.bindings.push_back(std::move(b));
        }
    }
    return p;
}

} // namespace avgen::params
