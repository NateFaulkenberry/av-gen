#include "contact/rules.hpp"

#include "contact/marks.hpp"
#include "contact/sounds.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <limits>

namespace avgen::contact {

using nlohmann::json;

namespace {

FieldDesc number(const char* name, float fallback, float least, float most, const char* docs) {
    return {name, FieldKind::Number, glm::vec3(fallback), least, most, {}, docs};
}
FieldDesc color(const char* name, glm::vec3 fallback, const char* docs) {
    return {name, FieldKind::Color, fallback, 0.0f, 1.0f, {}, docs};
}

// What each look of a burst starts from: the fields a rule leaves out.
struct Look {
    const char* name;
    glm::vec3 color;
    float count, size, speed, life, glow, spread, fall;
};
constexpr Look kLooks[] = {
    {"spores", {0.55f, 1.0f, 0.75f}, 40, 0.014f, 0.7f, 4.0f, 1.0f, 0.75f, -0.04f},
    {"dust", {0.62f, 0.54f, 0.44f}, 18, 0.10f, 0.7f, 1.4f, 0.0f, 0.9f, 0.05f},
    {"splash", {0.75f, 0.88f, 1.0f}, 45, 0.018f, 2.4f, 0.9f, 0.3f, 0.5f, 1.0f},
    {"sparks", {1.0f, 0.62f, 0.2f}, 22, 0.018f, 2.6f, 0.8f, 8.0f, 0.7f, 0.7f},
    {"petals", {1.0f, 0.62f, 0.78f}, 14, 0.06f, 0.9f, 3.0f, 0.0f, 0.8f, 0.12f},
};

std::array<ResponseDesc, kDoCount> made() {
    std::vector<const char*> looks;
    for (const Look& l : kLooks) {
        looks.push_back(l.name);
    }
    const Look& first = kLooks[0];
    std::vector<const char*> sounds;
    for (std::size_t i = 0; i < kSoundCount; ++i) {
        sounds.push_back(soundName(static_cast<Sound>(i)));
    }
    return {{
        {"glow", "The surface lights up where it was touched and fades. It lies on whatever is there: ground, a floor, a rock. It does not light the things near it.",
         {color("color", {0.25f, 1.0f, 0.8f}, "Its colour, red green blue, 0 to 1"),
          number("intensity", 2.0f, 0.0f, 50.0f, "How bright: 1 is about as bright as a lit surface"),
          number("radius", 0.6f, 0.05f, 10.0f, "Metres"),
          number("grow", 0.25f, 0.0f, 10.0f, "Metres it spreads by as it fades"),
          number("fade", 4.0f, 0.1f, 30.0f, "Seconds until it is dark again")},
         512, 1024},
        {"burst", "Specks thrown up from where it was touched. look sets the rest; give any of the others to change it.",
         {{"look", FieldKind::Choice, glm::vec3(0.0f), 0.0f, 0.0f, looks, "What they are"},
          color("color", first.color, "Their colour, red green blue, 0 to 1"),
          number("count", first.count, 1.0f, 200.0f, "Specks for a hard contact; a light one throws fewer"),
          number("size", first.size, 0.002f, 1.0f, "Metres across"),
          number("speed", first.speed, 0.0f, 20.0f, "Metres a second as they leave"),
          number("life", first.life, 0.1f, 12.0f, "Seconds"),
          number("glow", first.glow, 0.0f, 50.0f, "Light of their own; 0 is lit by the scene"),
          number("spread", first.spread, 0.0f, 1.0f, "0 straight up, 1 every way"),
          number("fall", first.fall, -1.0f, 2.0f, "Of a stone's weight: 1 falls, 0 hangs, under 0 rises")},
         64, 64},
        {"ripple", "Rings spread over the water from where it was touched. Only contacts with water make them.",
         {number("strength", 0.6f, 0.0f, 3.0f, "How high they stand"),
          number("radius", 2.5f, 0.2f, 20.0f, "Metres they reach"),
          number("life", 2.5f, 0.2f, 12.0f, "Seconds")},
         32, 32},
        {"signal", "Sends a signal that effects, routes and triggers can use, as they use a beat.",
         {{"name", FieldKind::Text, {}, 0.0f, 0.0f, {}, "Its name, which begins with 'contact.': contact.moss"}}, 0, 0},
        {"pulse",
         "Adds to a parameter for a moment, as a route does. {entity} and {other} in the path are the names of what touched and "
         "what was touched.",
         {{"parameter", FieldKind::Text, {}, 0.0f, 0.0f, {}, "The parameter's path"},
          number("amount", 1.0f, -1000.0f, 1000.0f, "Added at its height"),
          number("fade", 1.0f, 0.05f, 30.0f, "Seconds")},
         0, 0},
        {"sound",
         "Plays a short sound under the music, in videos and in Studio, but not in a live show. Every one is made here, differs a little each time, and "
         "follows how hard the contact was.",
         {{"play", FieldKind::Choice, glm::vec3(0.0f), 0.0f, 0.0f, sounds,
           "step a foot, thud a landing, rustle leaves, splash water, chime a quiet glassy note"},
          number("hardness", 0.2f, 0.0f, 1.0f, "Of what was touched: 0 moss, 0.5 wood, 1 stone"),
          number("pitch", 1.0f, 0.5f, 2.0f, "Times as high: under 1 for a bigger body"),
          number("level", 0.0f, kSoundLevelLeast, 0.0f, "dB down from its place, which is 12 dB under the music")},
         6, 2},
        {"mark",
         "The ground keeps a print: of a foot, of something that landed, or a trail along the way a body went. It lies on ground, "
         "floors and rocks, never on water, plants or characters, and is shaded in: the ground keeps its shape. A crowd's prints wear the ground where many have walked.",
         {{"shape", FieldKind::Choice, glm::vec3(0.0f), 0.0f, 0.0f, {"foot", "hoof", "round", "trail"},
           "foot a sole, hoof a cloven print, round a dent, trail a strip along the way a body went, whatever kind the rule names. "
           "What lands leaves a round dent"},
          number("size", 0.0f, 0.0f, 20.0f, "Metres long, or wide for a trail; 0 as big as what made it"),
          number("depth", 0.04f, 0.0f, 0.5f, "Metres it is pressed in: 0.06 snow, 0.03 mud, 0.015 sand"),
          number("rim", 0.0f, 0.0f, 0.2f, "Metres pushed up round it"),
          number("wet", 0.0f, 0.0f, 1.0f, "How wet: darker and shinier"),
          color("color", {1.0f, 1.0f, 1.0f}, "Of its stain and its glow, red green blue, 0 to 1"),
          number("stain", 0.0f, 0.0f, 1.0f, "How much of the ground's own colour it takes the place of"),
          number("glow", 0.0f, 0.0f, 20.0f, "How bright it shines: 1 is about as bright as a lit surface"),
          number("flatten", 0.0f, 0.0f, 1.0f, "How far grass is pressed down where it lies"),
          number("seconds", 0.0f, 0.0f, 3600.0f, "How long it lasts; 0 is the whole piece"),
          number("dries", 60.0f, 0.5f, 3600.0f, "Seconds until it is dry"),
          number("dims", 60.0f, 0.5f, 3600.0f, "Seconds until its glow has gone")},
         8192, 8192},
    }};
}

std::string lowered(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

bool contains(std::string_view name, const Names& words) {
    const std::string low = lowered(name);
    return std::any_of(words.begin(), words.end(), [&](const std::string& w) { return low.find(lowered(w)) != std::string::npos; });
}

std::string listed(const std::vector<std::string>& names) {
    std::string out;
    for (const std::string& n : names) {
        out += (out.empty() ? "" : ", ") + n;
    }
    return out;
}

int fieldOf(const ResponseDesc& desc, std::string_view name) {
    for (std::size_t i = 0; i < desc.fields.size(); ++i) {
        if (name == desc.fields[i].name) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

std::string fieldNames(const ResponseDesc& desc) {
    std::vector<std::string> out;
    for (const FieldDesc& f : desc.fields) {
        out.emplace_back(f.name);
    }
    return listed(out);
}

std::string kindNames() {
    std::vector<std::string> out;
    for (const ResponseDesc& d : responseKinds()) {
        out.emplace_back(d.name);
    }
    return listed(out);
}

// 0.1f is written 0.1, not 0.10000000149.
json tidy(float v) { return std::strtod(fmt::format("{}", v).c_str(), nullptr); }

void applyLook(Response& r) {
    const Look& look = kLooks[static_cast<std::size_t>(r.values[0].x)];
    r.values[1] = look.color;
    const float rest[] = {look.count, look.size, look.speed, look.life, look.glow, look.spread, look.fall};
    for (std::size_t i = 0; i < std::size(rest); ++i) {
        r.values[2 + i] = glm::vec3(rest[i]);
    }
}

Result<void> setField(Response& r, const std::string& name, const json& v, const std::string& where) {
    const ResponseDesc& desc = responseDesc(r.kind);
    const int at = fieldOf(desc, name);
    if (at < 0) {
        return fail("contacts: {}: {} has no '{}'; it has {}", where, desc.name, name, fieldNames(desc));
    }
    const FieldDesc& f = desc.fields[static_cast<std::size_t>(at)];
    glm::vec3& out = r.values[static_cast<std::size_t>(at)];
    switch (f.kind) {
    case FieldKind::Number: {
        if (!v.is_number()) {
            return fail("contacts: {}: {}.{} is a number", where, desc.name, name);
        }
        const auto x = v.get<float>();
        if (!(x >= f.least && x <= f.most)) {
            return fail("contacts: {}: {}.{} is {} to {}, not {}", where, desc.name, name, f.least, f.most, x);
        }
        out = glm::vec3(x);
        return {};
    }
    case FieldKind::Color:
        if (!v.is_array() || v.size() != 3 || !v[0].is_number() || !v[1].is_number() || !v[2].is_number()) {
            return fail("contacts: {}: {}.{} is [red, green, blue], each 0 to 1", where, desc.name, name);
        }
        out = glm::clamp(glm::vec3(v[0].get<float>(), v[1].get<float>(), v[2].get<float>()), 0.0f, 1.0f);
        return {};
    case FieldKind::Choice: {
        const std::string want = v.is_string() ? v.get<std::string>() : std::string{};
        for (std::size_t i = 0; i < f.choices.size(); ++i) {
            if (want == f.choices[i]) {
                out = glm::vec3(static_cast<float>(i));
                return {};
            }
        }
        return fail("contacts: {}: {}.{} is one of {}", where, desc.name, name, listed({f.choices.begin(), f.choices.end()}));
    }
    case FieldKind::Text:
        if (!v.is_string() || v.get<std::string>().empty()) {
            return fail("contacts: {}: {}.{} is a name", where, desc.name, name);
        }
        r.text = v.get<std::string>();
        return {};
    }
    return {};
}

Result<void> checkText(const Response& r, const std::string& where) {
    if (r.kind == Do::Signal && (!r.text.starts_with("contact.") || r.text.size() <= 8)) {
        return fail("contacts: {}: a signal needs a name that begins with 'contact.', as contact.moss", where);
    }
    if (r.kind == Do::Pulse) {
        if (r.text.empty()) {
            return fail("contacts: {}: a pulse needs a parameter", where);
        }
        for (const char* begin : {"entities/", "crowds/"}) {
            if (r.text.starts_with(begin)) {
                return fail("contacts: {}: a pulse cannot change how characters behave ('{}'), because what they touch follows from "
                            "it. Pulse a colour, a light or a material",
                            where, r.text);
            }
        }
        for (const char* end : {"/position", "/rotation", "/scale"}) {
            if (r.text.ends_with(end)) {
                return fail("contacts: {}: a pulse cannot move, turn or resize things, because contacts are worked out from where "
                            "things are. Pulse a colour, a light or a material instead of '{}'",
                            where, r.text);
            }
        }
    }
    return {};
}

Result<Names> namesOf(const json& j, const std::string& where) {
    Names out;
    if (j.is_string()) {
        out.push_back(j.get<std::string>());
    } else if (j.is_array() && std::all_of(j.begin(), j.end(), [](const json& v) { return v.is_string(); })) {
        out = j.get<Names>();
    } else {
        return fail("contacts: {} is a name or a list of names", where);
    }
    std::erase(out, std::string{});
    return out;
}
json namesJson(const Names& names) { return names.size() == 1 ? json(names.front()) : json(names); }

Result<void> onlyKeys(const json& j, const std::vector<std::string>& keys, const std::string& where) {
    if (!j.is_object()) {
        return fail("contacts: {} is an object", where);
    }
    for (const auto& [key, value] : j.items()) {
        if (std::find(keys.begin(), keys.end(), key) == keys.end()) {
            return fail("contacts: {} has no '{}'; it has {}", where, key, listed(keys));
        }
    }
    return {};
}

template <typename E>
Result<std::vector<E>> enumsOf(const json& j, bool (*from)(std::string_view, E&), const std::string& where, const char* what) {
    auto names = namesOf(j, where);
    if (!names) {
        return std::unexpected(names.error());
    }
    std::vector<E> out;
    for (const std::string& n : *names) {
        E e{};
        if (!from(n, e)) {
            return fail("contacts: {} is {}, not '{}'", where, what, n);
        }
        out.push_back(e);
    }
    return out;
}

Result<When> whenOf(const json& j, const std::string& where) {
    When w;
    if (auto ok = onlyKeys(j, {"kind", "with", "surface", "entity", "other", "minIntensity"}, where + ".when"); !ok) {
        return std::unexpected(ok.error());
    }
    if (j.contains("kind")) {
        auto v = enumsOf<Kind>(j.at("kind"), kindFromName, where + ".when.kind", "foot, hand, body, object or landing");
        if (!v) {
            return std::unexpected(v.error());
        }
        w.kinds = std::move(*v);
    }
    if (j.contains("with")) {
        auto v = enumsOf<With>(j.at("with"), withFromName, where + ".when.with", "ground, water, plant, character or object");
        if (!v) {
            return std::unexpected(v.error());
        }
        w.with = std::move(*v);
    }
    for (const auto& [key, out] : {std::pair{"surface", &w.surface}, std::pair{"entity", &w.entity}, std::pair{"other", &w.other}}) {
        if (j.contains(key)) {
            auto v = namesOf(j.at(key), where + ".when." + key);
            if (!v) {
                return std::unexpected(v.error());
            }
            *out = std::move(*v);
        }
    }
    if (j.contains("minIntensity")) {
        const json& v = j.at("minIntensity");
        if (!v.is_number() || v.get<double>() < 0.0 || v.get<double>() > 1.0) {
            return fail("contacts: {}.when.minIntensity is a number, 0 to 1", where);
        }
        w.minIntensity = v.get<float>();
    }
    return w;
}

json whenJson(const When& w) {
    json j = json::object();
    const auto put = [&](const char* key, const Names& names) {
        if (!names.empty()) {
            j[key] = namesJson(names);
        }
    };
    Names kinds, with;
    for (const Kind k : w.kinds) {
        kinds.emplace_back(kindName(k));
    }
    for (const With k : w.with) {
        with.emplace_back(withName(k));
    }
    put("kind", kinds);
    put("with", with);
    put("surface", w.surface);
    put("entity", w.entity);
    put("other", w.other);
    if (w.minIntensity > 0.0f) {
        j["minIntensity"] = tidy(w.minIntensity);
    }
    return j;
}

// What differs from what it would be if left out.
json responseJson(const Response& r) {
    const ResponseDesc& desc = responseDesc(r.kind);
    Response plain = makeResponse(r.kind);
    json fields = json::object();
    for (std::size_t i = 0; i < desc.fields.size(); ++i) {
        const FieldDesc& f = desc.fields[i];
        const glm::vec3& v = r.values[i];
        if (f.kind == FieldKind::Text) {
            fields[f.name] = r.text;
        } else if (f.kind == FieldKind::Choice) {
            fields[f.name] = f.choices[static_cast<std::size_t>(v.x)];
            plain.values[i] = v;
            if (r.kind == Do::Burst) {
                applyLook(plain);
            }
        } else if (v != plain.values[i]) {
            fields[f.name] = f.kind == FieldKind::Color ? json::array({tidy(v.x), tidy(v.y), tidy(v.z)}) : tidy(v.x);
        }
    }
    return json{{desc.name, fields}};
}

// "glow.radius" in a rule's responses: every one of that kind.
Result<void> setPath(std::vector<Response>& does, const std::string& path, const json& value, const std::string& where) {
    const std::size_t dot = path.find('.');
    Do kind{};
    if (dot == std::string::npos || !doFromName(std::string_view(path).substr(0, dot), kind)) {
        return fail("contacts: {}: '{}' is not a response and a field of it, as glow.radius", where, path);
    }
    const std::string field = path.substr(dot + 1);
    bool any = false;
    for (Response& r : does) {
        if (r.kind != kind) {
            continue;
        }
        any = true;
        if (auto ok = setField(r, field, value, where); !ok) {
            return ok;
        }
        if (field == "look") {
            applyLook(r);
        }
    }
    if (!any) {
        return fail("contacts: {}: the rule does no {}", where, path.substr(0, dot));
    }
    return {};
}

Result<SurfaceRule> surfaceOf(const json& j) {
    SurfaceRule out;
    if (auto ok = onlyKeys(j, {"name", "match"}, "a surface"); !ok) {
        return std::unexpected(ok.error());
    }
    out.name = j.contains("name") && j.at("name").is_string() ? j.at("name").get<std::string>() : std::string{};
    if (out.name.empty()) {
        return fail("contacts: a surface needs a name");
    }
    const std::string where = "surface '" + out.name + "'";
    const json match = j.value("match", json::object());
    if (auto ok = onlyKeys(match, {"material", "node", "tag"}, where + ".match"); !ok) {
        return std::unexpected(ok.error());
    }
    for (const auto& [key, names] : {std::pair{"material", &out.material}, std::pair{"node", &out.node}, std::pair{"tag", &out.tag}}) {
        if (match.contains(key)) {
            auto v = namesOf(match.at(key), where + ".match." + key);
            if (!v) {
                return std::unexpected(v.error());
            }
            *names = std::move(*v);
        }
    }
    if (out.material.empty() && out.node.empty() && out.tag.empty()) {
        return fail("contacts: {} matches nothing: give match a material, a node or a tag", where);
    }
    return out;
}

Result<Rule> ruleOf(const json& j) {
    Rule out;
    out.name = j.is_object() && j.contains("name") && j.at("name").is_string() ? j.at("name").get<std::string>() : std::string{};
    if (out.name.empty()) {
        return fail("contacts: a rule needs a name");
    }
    const std::string where = "rule '" + out.name + "'";
    if (auto ok = onlyKeys(j, {"name", "when", "do", "enabled"}, where); !ok) {
        return std::unexpected(ok.error());
    }
    auto when = whenOf(j.value("when", json::object()), where);
    if (!when) {
        return std::unexpected(when.error());
    }
    out.when = std::move(*when);
    if (j.contains("enabled")) {
        if (!j.at("enabled").is_boolean()) {
            return fail("contacts: {}.enabled is true or false", where);
        }
        out.enabled = j.at("enabled").get<bool>();
    }
    const json does = j.value("do", json());
    if (!does.is_array() || does.empty()) {
        return fail("contacts: {} does nothing: do is a list of responses ({})", where, kindNames());
    }
    for (const json& d : does) {
        auto response = responseFromJson(d, out.name);
        if (!response) {
            return std::unexpected(response.error());
        }
        out.does.push_back(std::move(*response));
    }
    return out;
}

Result<Override> overrideOf(const json& j, const RuleSet& rules) {
    Override out;
    if (auto ok = onlyKeys(j, {"rule", "shot", "from", "to", "entity", "enabled", "set"}, "an override"); !ok) {
        return std::unexpected(ok.error());
    }
    for (const auto& [key, text] : {std::pair{"rule", &out.rule}, std::pair{"shot", &out.shot}, std::pair{"entity", &out.entity}}) {
        if (j.contains(key)) {
            if (!j.at(key).is_string()) {
                return fail("contacts: an override's {} is a name", key);
            }
            *text = j.at(key).get<std::string>();
        }
    }
    const Rule* const rule = rules.find(out.rule);
    if (rule == nullptr) {
        return fail("contacts: an override names the rule '{}', and there is none", out.rule);
    }
    const std::string where = "the override of '" + out.rule + "'";
    if (out.shot.empty()) {
        if (!j.contains("from") || !j.contains("to") || !j.at("from").is_number() || !j.at("to").is_number()) {
            return fail("contacts: {} needs a shot, or from and to in seconds", where);
        }
        out.from = j.at("from").get<double>();
        out.to = j.at("to").get<double>();
        if (out.to <= out.from) {
            return fail("contacts: {} ends before it starts", where);
        }
    } else if (j.contains("from") || j.contains("to")) {
        return fail("contacts: {} has a shot and seconds; give one of them", where);
    }
    if (j.contains("enabled")) {
        if (!j.at("enabled").is_boolean()) {
            return fail("contacts: {}: enabled is true or false", where);
        }
        out.enabled = j.at("enabled").get<bool>() ? 1 : 0;
    }
    const json set = j.value("set", json::object());
    if (!set.is_object()) {
        return fail("contacts: {}: set is an object, as {{\"glow.radius\": 2}}", where);
    }
    for (const auto& [path, value] : set.items()) {
        out.set.emplace_back(path, value);
    }
    // A look brings its own settings, so it comes before what is set beside it.
    std::stable_partition(out.set.begin(), out.set.end(), [](const auto& s) { return s.first.ends_with(".look"); });
    std::vector<Response> trial = rule->does;
    for (const auto& [path, value] : out.set) {
        if (auto ok = setPath(trial, path, value, where); !ok) {
            return std::unexpected(ok.error());
        }
    }
    for (const Response& r : trial) {
        if (auto ok = checkText(r, where); !ok) {
            return std::unexpected(ok.error());
        }
    }
    if (out.set.empty() && out.enabled < 0) {
        return fail("contacts: {} changes nothing: give it set, or enabled", where);
    }
    return out;
}

} // namespace

const std::array<ResponseDesc, kDoCount>& responseKinds() {
    static const std::array<ResponseDesc, kDoCount> kinds = made();
    return kinds;
}
const ResponseDesc& responseDesc(Do kind) { return responseKinds()[static_cast<std::size_t>(kind)]; }

bool doFromName(std::string_view name, Do& out) {
    for (std::size_t i = 0; i < kDoCount; ++i) {
        if (name == responseKinds()[i].name) {
            out = static_cast<Do>(i);
            return true;
        }
    }
    return false;
}

float Response::number(std::string_view field) const { return color(field).x; }
glm::vec3 Response::color(std::string_view field) const {
    const int at = fieldOf(responseDesc(kind), field);
    return at >= 0 ? values[static_cast<std::size_t>(at)] : glm::vec3(0.0f);
}
double Response::seconds() const {
    switch (kind) {
    case Do::Glow:
    case Do::Pulse: return static_cast<double>(number("fade"));
    case Do::Burst:
    case Do::Ripple: return static_cast<double>(number("life"));
    case Do::Sound: return soundSeconds(static_cast<Sound>(static_cast<std::size_t>(number("play"))));
    case Do::Mark: return number("seconds") > 0.0f ? static_cast<double>(number("seconds")) : kOpen;
    case Do::Signal: break;
    }
    return 0.0;
}

Response makeResponse(Do kind) {
    Response r;
    r.kind = kind;
    for (const FieldDesc& f : responseDesc(kind).fields) {
        r.values.push_back(f.fallback);
    }
    return r;
}

bool anyOf(const Names& names, std::string_view name) {
    return names.empty() || std::any_of(names.begin(), names.end(), [&](const std::string& n) {
               return n.back() == '*' ? name.starts_with(std::string_view(n).substr(0, n.size() - 1)) : name == n;
           });
}

RuleSet::RuleSet() {
    for (std::size_t i = 0; i < kDoCount; ++i) {
        budgets[i] = {responseKinds()[i].featured, responseKinds()[i].crowd};
    }
}

const Rule* RuleSet::find(std::string_view name) const {
    const auto it = std::find_if(rules.begin(), rules.end(), [&](const Rule& r) { return r.name == name; });
    return it != rules.end() ? &*it : nullptr;
}

Result<Response> responseFromJson(const json& j, const std::string& rule) {
    if (!j.is_object() || j.size() != 1) {
        return fail("contacts: rule '{}': each thing it does is one response with its settings, as {{\"glow\": {{\"radius\": 0.6}}}}", rule);
    }
    const std::string name = j.begin().key();
    const json& fields = j.begin().value();
    Do kind{};
    if (!doFromName(name, kind)) {
        return fail("contacts: rule '{}': '{}' is not a response; there is {}", rule, name, kindNames());
    }
    if (!fields.is_object()) {
        return fail("contacts: rule '{}': the settings of {} are an object", rule, name);
    }
    const std::string where = "rule '" + rule + "'";
    Response r = makeResponse(kind);
    if (kind == Do::Burst && fields.contains("look")) {
        if (auto ok = setField(r, "look", fields.at("look"), where); !ok) {
            return std::unexpected(ok.error());
        }
        applyLook(r);
    }
    for (const auto& [field, value] : fields.items()) {
        if (auto ok = setField(r, field, value, where); !ok) {
            return std::unexpected(ok.error());
        }
    }
    if (auto ok = checkText(r, where); !ok) {
        return std::unexpected(ok.error());
    }
    return r;
}

bool playsSounds(const RuleSet& rules) {
    return std::any_of(rules.rules.begin(), rules.rules.end(), [&](const Rule& r) {
        const bool sounds = std::any_of(r.does.begin(), r.does.end(), [](const Response& a) { return a.kind == Do::Sound; });
        return sounds && (r.enabled || std::any_of(rules.overrides.begin(), rules.overrides.end(), [&](const Override& o) {
                              return o.rule == r.name && o.enabled == 1;
                          }));
    });
}

Result<RuleSet> rulesFromJson(const json& j) {
    RuleSet out;
    if (auto ok = onlyKeys(j, {"surfaces", "rules", "overrides", "crowd", "budgets", "sound"}, "the block"); !ok) {
        return std::unexpected(ok.error());
    }
    for (const char* list : {"surfaces", "rules", "overrides"}) {
        if (j.contains(list) && !j.at(list).is_array()) {
            return fail("contacts: {} is a list", list);
        }
    }
    for (const json& s : j.value("surfaces", json::array())) {
        auto surface = surfaceOf(s);
        if (!surface) {
            return std::unexpected(surface.error());
        }
        if (std::any_of(out.surfaces.begin(), out.surfaces.end(), [&](const SurfaceRule& o) { return o.name == surface->name; })) {
            return fail("contacts: two surfaces are named '{}'", surface->name);
        }
        out.surfaces.push_back(std::move(*surface));
    }
    for (const json& r : j.value("rules", json::array())) {
        auto rule = ruleOf(r);
        if (!rule) {
            return std::unexpected(rule.error());
        }
        if (out.find(rule->name) != nullptr) {
            return fail("contacts: two rules are named '{}'", rule->name);
        }
        out.rules.push_back(std::move(*rule));
    }
    for (const json& o : j.value("overrides", json::array())) {
        auto over = overrideOf(o, out);
        if (!over) {
            return std::unexpected(over.error());
        }
        out.overrides.push_back(std::move(*over));
    }
    if (j.contains("crowd")) {
        auto v = namesOf(j.at("crowd"), "crowd");
        if (!v) {
            return std::unexpected(v.error());
        }
        out.crowd = std::move(*v);
    }
    const json sound = j.value("sound", json::object());
    if (auto ok = onlyKeys(sound, {"on", "level"}, "sound"); !ok) {
        return std::unexpected(ok.error());
    }
    if (sound.contains("on")) {
        if (!sound.at("on").is_boolean()) {
            return fail("contacts: sound.on is true or false");
        }
        out.sound.on = sound.at("on").get<bool>();
    }
    if (sound.contains("level")) {
        const json& v = sound.at("level");
        if (!v.is_number() || v.get<float>() < kSoundLevelLeast || v.get<float>() > 0.0f) {
            return fail("contacts: sound.level is dB, {} to 0", kSoundLevelLeast);
        }
        out.sound.level = v.get<float>();
    }
    const json budgets = j.value("budgets", json::object());
    if (!budgets.is_object()) {
        return fail("contacts: budgets is an object");
    }
    for (const auto& [name, b] : budgets.items()) {
        Do kind{};
        if (!doFromName(name, kind) || responseDesc(kind).featured == 0) {
            return fail("contacts: budgets has no '{}'; it has glow, burst, ripple, sound and mark", name);
        }
        if (auto ok = onlyKeys(b, {"featured", "crowd"}, "budgets." + name); !ok) {
            return std::unexpected(ok.error());
        }
        // What the picture can hold of each (rendering/contact_answers.hpp).
        const std::int64_t kMost = kind == Do::Glow ? 4096 : kind == Do::Burst ? 256 : kind == Do::Sound ? 16 : kind == Do::Mark ? 16384 : 32;
        Budget& budget = out.budgets[static_cast<std::size_t>(kind)];
        for (const auto& [key, n] : {std::pair{"featured", &budget.featured}, std::pair{"crowd", &budget.crowd}}) {
            if (!b.contains(key)) {
                continue;
            }
            if (!b.at(key).is_number_integer() || b.at(key).get<std::int64_t>() < 0 || b.at(key).get<std::int64_t>() > kMost) {
                return fail("contacts: budgets.{}.{} is a whole number, 0 to {}", name, key, kMost);
            }
            *n = b.at(key).get<std::uint32_t>();
        }
    }
    return out;
}

json rulesToJson(const RuleSet& rules) {
    json j = json::object();
    for (const SurfaceRule& s : rules.surfaces) {
        json match = json::object();
        for (const auto& [key, names] : {std::pair{"material", &s.material}, std::pair{"node", &s.node}, std::pair{"tag", &s.tag}}) {
            if (!names->empty()) {
                match[key] = namesJson(*names);
            }
        }
        j["surfaces"].push_back({{"name", s.name}, {"match", match}});
    }
    for (const Rule& r : rules.rules) {
        json one{{"name", r.name}, {"when", whenJson(r.when)}, {"do", json::array()}};
        for (const Response& d : r.does) {
            one["do"].push_back(responseJson(d));
        }
        if (!r.enabled) {
            one["enabled"] = false;
        }
        j["rules"].push_back(std::move(one));
    }
    for (const Override& o : rules.overrides) {
        json one{{"rule", o.rule}};
        if (o.shot.empty()) {
            one["from"] = o.from;
            one["to"] = o.to;
        } else {
            one["shot"] = o.shot;
        }
        if (!o.entity.empty()) {
            one["entity"] = o.entity;
        }
        if (o.enabled >= 0) {
            one["enabled"] = o.enabled != 0;
        }
        for (const auto& [path, value] : o.set) {
            one["set"][path] = value;
        }
        j["overrides"].push_back(std::move(one));
    }
    if (!rules.crowd.empty()) {
        j["crowd"] = namesJson(rules.crowd);
    }
    const RuleSet plain;
    if (!rules.sound.on) {
        j["sound"]["on"] = false;
    }
    if (rules.sound.level != 0.0f) {
        j["sound"]["level"] = tidy(rules.sound.level);
    }
    for (std::size_t i = 0; i < kDoCount; ++i) {
        if (rules.budgets[i] != plain.budgets[i]) {
            j["budgets"][responseKinds()[i].name] = {{"featured", rules.budgets[i].featured}, {"crowd", rules.budgets[i].crowd}};
        }
    }
    return j;
}

std::string_view namedSurface(const RuleSet& rules, std::string_view material, std::string_view node, std::span<const std::string> tags) {
    for (const SurfaceRule& s : rules.surfaces) {
        const bool tagged = std::any_of(tags.begin(), tags.end(), [&](const std::string& t) {
            return std::find(s.tag.begin(), s.tag.end(), t) != s.tag.end();
        });
        if ((s.material.empty() || contains(material, s.material)) && (s.node.empty() || contains(node, s.node)) &&
            (s.tag.empty() || tagged)) {
            return s.name;
        }
    }
    return {};
}

Cause causeOf(const ContactLog& log, std::uint32_t record, const RuleSet& rules) {
    const Record& r = log.records()[record];
    Cause c;
    c.at = r.begin;
    c.intensity = r.intensity;
    c.kind = r.kind;
    c.with = r.with;
    c.index = record;
    c.point = r.point;
    c.normal = r.normal;
    c.direction = r.direction;
    c.size = r.size;
    c.entity = log.name(r.entity);
    c.other = log.name(r.other);
    c.surface = log.name(r.surface);
    c.crowd = !rules.crowd.empty() && anyOf(rules.crowd, c.entity);
    return c;
}

Cause causeOf(const ContactLog& log, const Print& print, const RuleSet& rules) {
    Cause c = causeOf(log, print.record, rules);
    c.at = print.at;
    c.point = print.point;
    c.normal = print.normal;
    c.direction = print.direction;
    c.sole = print.size;
    return c;
}

Cause causeOf(const crowd::Footfall& f, std::string_view group, std::string_view surface) {
    Cause c;
    c.at = f.at;
    c.intensity = f.intensity;
    c.with = f.water ? With::Water : With::Ground;
    c.crowd = true;
    c.index = f.agent;
    c.size = f.size;
    c.point = f.point;
    c.direction = glm::vec3(std::sin(f.yaw), 0.0f, std::cos(f.yaw));
    c.entity = group;
    c.other = "ground";
    c.surface = surface;
    return c;
}

bool causeOf(const ContactLog& log, std::uint32_t sample, const RuleSet& rules, Cause& c) {
    const PathSample& s = log.path()[sample];
    if (!s.went || s.surface == kNoName || s.above > 0.12f * std::max(s.height, 0.5f)) {
        return false;
    }
    c = Cause{};
    c.entity = log.name(s.entity);
    if (!rules.crowd.empty() && anyOf(rules.crowd, c.entity)) {
        return false; // one of a crowd: its steps wear the ground
    }
    c.at = s.at;
    c.intensity = 1.0f;
    c.kind = Kind::Body;
    c.path = true;
    c.index = sample;
    c.point = s.position - glm::vec3(0.0f, s.above, 0.0f);
    c.normal = s.normal;
    c.direction = s.direction;
    c.size = 2.0f * s.radius;
    c.other = "ground";
    c.surface = log.name(s.surface);
    return true;
}

std::string pulsePath(const std::string& path, const Cause& cause) {
    std::string out = path;
    for (const auto& [word, name] : {std::pair{std::string_view("{entity}"), cause.entity}, std::pair{std::string_view("{other}"), cause.other}}) {
        for (std::size_t at = out.find(word); at != std::string::npos; at = out.find(word, at + name.size())) {
            out.replace(at, word.size(), name);
        }
    }
    return out;
}

const char* heldName(Held held) {
    switch (held) {
    case Held::No: return "no";
    case Held::Budget: return "budget";
    case Held::TooLight: return "too_light";
    case Held::Off: return "off";
    case Held::Again: return "again";
    case Held::Already: return "from_the_start";
    }
    return "no";
}

double riseOf(double seconds) { return std::min(0.2, 0.5 * seconds); }

float envelope(double age, double seconds) {
    if (age < 0.0 || age >= seconds) {
        return 0.0f;
    }
    const auto left = static_cast<float>(1.0 - age / seconds);
    return glm::smoothstep(0.0f, 1.0f, static_cast<float>(age / riseOf(seconds))) * left * left;
}

void Responder::set(RuleSet rules, std::span<const ShotSpan> shots) {
    rules_ = std::move(rules);
    spans_.assign(rules_.rules.size(), {});
    wants_.fill(false);
    longest_ = 0.0;
    any_ = false;
    for (std::uint32_t o = 0; o < rules_.overrides.size(); ++o) {
        const Override& over = rules_.overrides[o];
        for (std::size_t r = 0; r < rules_.rules.size(); ++r) {
            if (rules_.rules[r].name != over.rule) {
                continue;
            }
            if (over.shot.empty()) {
                spans_[r].push_back({o, over.from, over.to});
                continue;
            }
            for (const ShotSpan& s : shots) {
                if (s.name == over.shot) {
                    spans_[r].push_back({o, s.from, s.to});
                }
            }
        }
    }
    const auto count = [&](const std::vector<Response>& does) {
        for (const Response& d : does) {
            any_ = true;
            wants_[static_cast<std::size_t>(d.kind)] = true;
            longest_ = d.kind == Do::Mark ? longest_ : std::max(longest_, d.seconds());
        }
    };
    for (std::size_t r = 0; r < rules_.rules.size(); ++r) {
        const Rule& rule = rules_.rules[r];
        const bool ever = rule.enabled || std::any_of(spans_[r].begin(), spans_[r].end(), [&](const Span& s) {
                              return rules_.overrides[s.change].enabled == 1;
                          });
        if (!ever) {
            continue;
        }
        count(rule.does);
        for (const Span& s : spans_[r]) {
            std::vector<Response> changed = rule.does;
            for (const auto& [path, value] : rules_.overrides[s.change].set) {
                static_cast<void>(setPath(changed, path, value, {})); // checked as the block was read
            }
            count(changed);
        }
    }
}

bool Responder::matches(const Rule& rule, const Cause& c) {
    const When& w = rule.when;
    return (w.kinds.empty() || c.path || std::find(w.kinds.begin(), w.kinds.end(), c.kind) != w.kinds.end()) &&
           (w.with.empty() || std::find(w.with.begin(), w.with.end(), c.with) != w.with.end()) && anyOf(w.surface, c.surface) &&
           anyOf(w.entity, c.entity) && anyOf(w.other, c.other);
}

bool Responder::settle(std::uint32_t rule, const Cause& cause, std::vector<Response>& what) const {
    bool on = rules_.rules[rule].enabled;
    what = rules_.rules[rule].does;
    for (const Span& s : spans_[rule]) {
        const Override& over = rules_.overrides[s.change];
        if (cause.at < s.from || cause.at >= s.to || (!over.entity.empty() && over.entity != cause.entity)) {
            continue;
        }
        on = over.enabled >= 0 ? over.enabled != 0 : on;
        for (const auto& [path, value] : over.set) {
            static_cast<void>(setPath(what, path, value, {}));
        }
    }
    return on;
}

void Responder::ask(const Cause& cause, bool held, std::vector<Answer>& out) const {
    std::vector<Response> what;
    for (std::uint32_t r = 0; r < rules_.rules.size(); ++r) {
        const Rule& rule = rules_.rules[r];
        if (!matches(rule, cause)) {
            continue;
        }
        const Held why = !settle(r, cause, what)                      ? Held::Off
                         : cause.intensity < rule.when.minIntensity ? Held::TooLight
                                                                    : Held::No;
        if (why != Held::No && !held) {
            continue;
        }
        for (std::uint32_t d = 0; d < what.size(); ++d) {
            if (what[d].kind == Do::Ripple && cause.with != With::Water) {
                continue;
            }
            const bool trail = what[d].kind == Do::Mark && static_cast<MarkShape>(static_cast<int>(what[d].number("shape"))) == MarkShape::Trail;
            // A crowd's way is not noted, only its steps: a trail of one is the ground its steps have worn.
            const bool steps = cause.crowd && cause.with == With::Ground && !cause.path;
            if (cause.path ? !trail : what[d].kind == Do::Mark && (cause.with != With::Ground || (trail && !steps))) {
                continue;
            }
            Answer& a = out.emplace_back();
            a.cause = cause;
            a.rule = r;
            a.response = d;
            a.until = cause.at + what[d].seconds();
            a.what = std::move(what[d]);
            a.held = why;
        }
    }
}

namespace {

bool newer(const Cause& a, const Cause& b) {
    if (a.at != b.at) {
        return a.at > b.at;
    }
    return a.crowd != b.crowd ? a.crowd : a.index > b.index;
}

std::uint32_t budgetOf(const RuleSet& rules, const Answer& a) {
    const auto k = static_cast<std::size_t>(a.what.kind);
    if (responseKinds()[k].featured == 0) {
        return std::numeric_limits<std::uint32_t>::max();
    }
    const std::uint32_t crowd = rules.budgets[k].crowd;
    return !a.cause.crowd ? rules.budgets[k].featured : a.what.kind == Do::Mark ? crowdPrints(crowd) : crowd;
}

} // namespace

// One takes a place when it is asked for, and the oldest of its kind gives one up. So whether one is still going needs
// no memory: fewer than the budget have been asked for since.
void Responder::at(std::span<const Cause> causes, double now, std::vector<Answer>& out) const {
    out.clear();
    std::vector<const Cause*> order;
    order.reserve(causes.size());
    for (const Cause& c : causes) {
        if (c.at <= now && now - c.at < longest_) {
            order.push_back(&c);
        }
    }
    std::sort(order.begin(), order.end(), [](const Cause* a, const Cause* b) { return newer(*a, *b); });
    std::array<std::array<std::uint32_t, 2>, kDoCount> since{};
    std::vector<Answer> asked;
    for (const Cause* c : order) {
        asked.clear();
        ask(*c, false, asked);
        for (auto it = asked.rbegin(); it != asked.rend(); ++it) { // of one cause's, the last asked for is the newest
            if (it->what.kind == Do::Sound || it->what.kind == Do::Mark) {
                continue;
            }
            const std::uint32_t budget = budgetOf(rules_, *it);
            const std::uint32_t place = since[static_cast<std::size_t>(it->what.kind)][c->crowd ? 1 : 0]++;
            if (place < budget && it->until > now) {
                it->weight = std::min(1.0f, static_cast<float>(budget - place) / (0.25f * static_cast<float>(budget)));
                out.push_back(std::move(*it));
            }
        }
    }
}

void Responder::all(std::span<const Cause> causes, std::vector<Answer>& out) const {
    out.clear();
    std::vector<const Cause*> order;
    order.reserve(causes.size());
    for (const Cause& c : causes) {
        order.push_back(&c);
    }
    std::sort(order.begin(), order.end(), [](const Cause* a, const Cause* b) { return newer(*b, *a); });
    std::array<std::array<std::vector<std::size_t>, 2>, kDoCount> asked;
    for (const Cause* c : order) {
        const std::size_t first = out.size();
        ask(*c, true, out);
        for (std::size_t i = first; i < out.size(); ++i) {
            if (out[i].held != Held::No) {
                out[i].until = c->at;
                continue;
            }
            std::vector<std::size_t>& mine = asked[static_cast<std::size_t>(out[i].what.kind)][c->crowd ? 1 : 0];
            const std::uint32_t budget = budgetOf(rules_, out[i]);
            if (out[i].what.kind == Do::Sound) {
                if (c->at <= 0.0) {
                    out[i].until = c->at;
                    out[i].held = Held::Already;
                    continue;
                }
                // A body pushing through grass touches a hundred blades: that is one rustle and then another, not a hundred,
                // and it must leave places for the steps. A crowd's people share a name, and their two places are limit enough.
                if (!c->crowd && std::any_of(mine.begin(), mine.end(), [&](std::size_t m) {
                        return out[m].rule == out[i].rule && out[m].response == out[i].response && out[m].cause.entity == c->entity &&
                               c->at < out[m].cause.at + 0.5 * out[m].what.seconds();
                    })) {
                    out[i].until = c->at;
                    out[i].held = Held::Again;
                    continue;
                }
                // One that is playing plays out, and there is no place for the next: a crowd's steps would cut each other
                // off after a few milliseconds.
                std::erase_if(mine, [&](std::size_t m) { return out[m].until <= c->at; });
                if (mine.size() >= budget) {
                    out[i].until = c->at;
                    out[i].held = Held::Budget;
                } else {
                    mine.push_back(i);
                }
                continue;
            }
            mine.push_back(i);
            if (mine.size() > budget) {
                Answer& old = out[mine[mine.size() - 1 - budget]];
                if (old.until > c->at) {
                    old.until = c->at;
                    old.held = Held::Budget;
                }
            }
        }
    }
}

} // namespace avgen::contact
