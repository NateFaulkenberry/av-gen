// ADR-2680..2683: refusals that teach, and the key lookup (`document.schema`). See api/patch_guidance.hpp.

#include "api/patch_guidance.hpp"

#include "ai/tool_api.hpp"
#include "scene/clouds.hpp"
#include "scene/composition.hpp"
#include "scene/volumetric_light.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <map>
#include <mutex>
#include <tuple>
#include <set>

namespace avgen::api {

using nlohmann::json;

// ---- schema walking ----------------------------------------------------------------------------------------------

const json* resolveSchemaRef(const json& root, const json& s) {
    const auto ref = s.find("$ref");
    if (ref == s.end() || !ref->is_string()) {
        return nullptr;
    }
    const std::string target = ref->get<std::string>();
    if (!target.starts_with("#/")) {
        return nullptr;
    }
    try {
        const json::json_pointer p(target.substr(1));
        return root.contains(p) ? &root.at(p) : nullptr;
    } catch (const json::exception&) {
        return nullptr;
    }
}

json standaloneSchema(const json& sub, const json& root) {
    json s = sub;
    if (s.is_object() && root.contains("$defs") && !s.contains("$defs")) {
        s["$defs"] = root.at("$defs");
    }
    return s;
}

bool schemaViews(const json& root, const json& s, const json& value, std::vector<const json*>& views, int depth) {
    if (!s.is_object() || depth > 32) {
        return true;
    }
    views.push_back(&s);
    if (const json* target = resolveSchemaRef(root, s)) {
        if (!schemaViews(root, *target, value, views, depth + 1)) {
            return false;
        }
    }
    if (const auto any = s.find("anyOf"); any != s.end() && any->is_array()) {
        for (const json& form : *any) {
            if (!ai::validateAgainstSchema(standaloneSchema(form, root), value, "value")) {
                return schemaViews(root, form, value, views, depth + 1);
            }
        }
        return false;
    }
    return true;
}

namespace {

std::string escapeToken(std::string_view token) {
    std::string out;
    for (const char c : token) {
        out += c == '~' ? std::string("~0") : c == '/' ? std::string("~1") : std::string(1, c);
    }
    return out;
}

std::string unescapeToken(std::string_view token) {
    std::string out;
    for (std::size_t i = 0; i < token.size(); ++i) {
        if (token[i] == '~' && i + 1 < token.size() && (token[i + 1] == '0' || token[i + 1] == '1')) {
            out += token[i + 1] == '0' ? '~' : '/';
            ++i;
        } else {
            out += token[i];
        }
    }
    return out;
}

std::vector<std::string> tokensOf(std::string_view pointer) {
    std::vector<std::string> out;
    if (pointer.empty()) {
        return out;
    }
    std::size_t i = pointer.front() == '/' ? 1 : 0;
    while (i <= pointer.size()) {
        const std::size_t end = pointer.find('/', i);
        out.push_back(unescapeToken(pointer.substr(i, end == std::string_view::npos ? std::string_view::npos : end - i)));
        if (end == std::string_view::npos) {
            break;
        }
        i = end + 1;
    }
    return out;
}

bool isIndex(std::string_view t) {
    return t == "*" || t == "-" || (!t.empty() && std::all_of(t.begin(), t.end(), [](char c) { return c >= '0' && c <= '9'; }));
}

std::string lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::size_t editDistance(std::string_view a, std::string_view b) {
    std::vector<std::size_t> prev(b.size() + 1);
    std::vector<std::size_t> cur(b.size() + 1);
    for (std::size_t j = 0; j <= b.size(); ++j) {
        prev[j] = j;
    }
    for (std::size_t i = 1; i <= a.size(); ++i) {
        cur[0] = i;
        for (std::size_t j = 1; j <= b.size(); ++j) {
            const std::size_t sub = prev[j - 1] + (a[i - 1] == b[j - 1] ? 0 : 1);
            cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, sub});
        }
        std::swap(prev, cur);
    }
    return prev[b.size()];
}

// How close `candidate` is to `key`: 0 the same but for case, 1..3 a typo, 10+ a shared stem (one names the other,
// "volumetric" in "volumetricLight"); nothing when unrelated.
std::optional<std::size_t> closeness(std::string_view key, std::string_view candidate) {
    const std::string a = lower(key);
    const std::string b = lower(candidate);
    if (a == b) {
        return 0;
    }
    const std::size_t limit = a.size() <= 4 ? 1 : a.size() <= 8 ? 2 : 3;
    if (const std::size_t d = editDistance(a, b); d <= limit) {
        return d;
    }
    const std::string& shorter = a.size() <= b.size() ? a : b;
    const std::string& longer = a.size() <= b.size() ? b : a;
    if (shorter.size() >= 4 && longer.find(shorter) != std::string::npos) {
        return 10 + (longer.size() - shorter.size());
    }
    return std::nullopt;
}

// Every schema object that applies at `s` with no value to choose by: itself, its `$ref`, every `anyOf` form.
void allViews(const json& root, const json& s, std::vector<const json*>& out, int depth = 0) {
    if (!s.is_object() || depth > 16) {
        return;
    }
    out.push_back(&s);
    if (const json* target = resolveSchemaRef(root, s)) {
        allViews(root, *target, out, depth + 1);
    }
    if (const auto any = s.find("anyOf"); any != s.end() && any->is_array()) {
        for (const json& form : *any) {
            allViews(root, form, out, depth + 1);
        }
    }
}

bool untypedIn(const std::vector<const json*>& views) {
    return std::any_of(views.begin(), views.end(), [](const json* v) { return v->value("x-avgen-untyped", false); });
}

// The sub-schema for `token` under the views, or null: a property, or the items of an array.
const json* childOf(const std::vector<const json*>& views, const std::string& token) {
    for (const json* v : views) {
        if (const auto props = v->find("properties"); props != v->end() && props->contains(token)) {
            return &props->at(token);
        }
    }
    if (isIndex(token)) {
        for (const json* v : views) {
            if (const auto items = v->find("items"); items != v->end() && items->is_object()) {
                return &*items;
            }
        }
    }
    return nullptr;
}

std::set<std::string> keysIn(const std::vector<const json*>& views) {
    std::set<std::string> out;
    for (const json* v : views) {
        if (const auto props = v->find("properties"); props != v->end() && props->is_object()) {
            for (const auto& [k, _] : props->items()) {
                out.insert(k);
            }
        }
    }
    return out;
}

// key -> the schema pointers it is read at, over the whole schema (anyOf forms included; a `$ref` is not re-entered
// while it is being walked, so the node's children do not recurse).
void indexKeys(const json& root, const json& s, const std::string& at, std::map<std::string, std::set<std::string>>& out,
               std::vector<std::string>& refStack, int depth = 0) {
    if (!s.is_object() || depth > 24) {
        return;
    }
    if (const auto ref = s.find("$ref"); ref != s.end() && ref->is_string()) {
        const std::string r = ref->get<std::string>();
        if (std::find(refStack.begin(), refStack.end(), r) != refStack.end()) {
            return;
        }
        if (const json* target = resolveSchemaRef(root, s)) {
            refStack.push_back(r);
            indexKeys(root, *target, at, out, refStack, depth + 1);
            refStack.pop_back();
        }
    }
    if (const auto any = s.find("anyOf"); any != s.end() && any->is_array()) {
        for (const json& form : *any) {
            indexKeys(root, form, at, out, refStack, depth + 1);
        }
    }
    if (const auto props = s.find("properties"); props != s.end() && props->is_object()) {
        for (const auto& [k, sub] : props->items()) {
            const std::string child = at + "/" + escapeToken(k);
            out[k].insert(child);
            indexKeys(root, sub, child, out, refStack, depth + 1);
        }
    }
    if (const auto items = s.find("items"); items != s.end() && items->is_object()) {
        indexKeys(root, *items, at + "/*", out, refStack, depth + 1);
    }
}

const std::map<std::string, std::set<std::string>>& keyIndex(const json& root) {
    // One index per schema document (the scene's and the project's are process-wide statics).
    static std::map<const json*, std::map<std::string, std::set<std::string>>> cache;
    static std::mutex mutex;
    const std::lock_guard lock(mutex);
    auto it = cache.find(&root);
    if (it == cache.end()) {
        std::map<std::string, std::set<std::string>> index;
        std::vector<std::string> stack;
        indexKeys(root, root, "", index, stack);
        // The guides' keys of untyped blocks are read too (a lobe's `c` is a key the engine reads).
        for (const BlockGuide& g : blockGuides()) {
            for (const auto& [k, _] : g.keys.items()) {
                index[k].insert(g.pointer + "/" + escapeToken(k));
            }
        }
        it = cache.emplace(&root, std::move(index)).first;
    }
    return it->second;
}

std::string parentOf(std::string_view pointer) {
    const std::size_t slash = pointer.rfind('/');
    return slash == std::string_view::npos ? std::string{} : std::string(pointer.substr(0, slash));
}

std::string lastTokenOf(std::string_view pointer) {
    const std::size_t slash = pointer.rfind('/');
    return unescapeToken(slash == std::string_view::npos ? pointer : pointer.substr(slash + 1));
}

std::size_t depthOf(std::string_view pointer) { return static_cast<std::size_t>(std::count(pointer.begin(), pointer.end(), '/')); }

// A pointer a patch can write to for a guide's schema pointer: a final `*` appends (`-`), an inner one is the first.
std::string writablePointer(std::string_view schemaPointer) {
    std::vector<std::string> tokens = tokensOf(schemaPointer);
    std::string out;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const std::string t = tokens[i] == "*" ? (i + 1 == tokens.size() ? "-" : "0") : tokens[i];
        out += "/" + escapeToken(t);
    }
    return out;
}

std::string where(std::string_view docPointer) {
    return docPointer.empty() ? std::string("at the scene's top level") : fmt::format("in {}", docPointer);
}

std::string quotedList(const std::vector<std::string>& items, std::string_view quote = "'") {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        out += (i == 0 ? "" : i + 1 == items.size() ? " or " : ", ") + std::string(quote) + items[i] + std::string(quote);
    }
    return out;
}

std::string plainList(const std::vector<std::string>& items) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        out += (i == 0 ? "" : ", ") + items[i];
    }
    return out;
}

KeyAdvice adviceFor(const json& root, const std::set<std::string>& candidates, const std::string& key,
                    const std::string& parentDocPointer, const std::string& parentSchemaPointer) {
    KeyAdvice a;
    a.key = key;
    a.parent = parentDocPointer;

    std::vector<std::pair<std::size_t, std::string>> near;
    for (const std::string& c : candidates) {
        if (const auto score = closeness(key, c)) {
            near.emplace_back(*score, c);
        }
    }
    std::sort(near.begin(), near.end());
    for (std::size_t i = 0; i < near.size() && i < 5; ++i) {
        a.didYouMean.push_back(near[i].second);
    }

    struct Hit {
        std::size_t rank;
        std::size_t depth;
        std::string pointer;
        bool operator<(const Hit& o) const { return std::tie(rank, depth, pointer) < std::tie(o.rank, o.depth, o.pointer); }
    };
    std::vector<Hit> hits;
    for (const auto& [k, pointers] : keyIndex(root)) {
        const auto score = closeness(key, k);
        if (!score) {
            continue;
        }
        // A key in another block is offered only when it is plainly the same word: the same name, one inside the
        // other (at least six letters), or one edit apart in a key of five letters or more. A looser match points at an
        // unrelated block ('bogus' is two edits from clouds' 'bobs') and its example sends the agent there.
        const bool strong = *score == 0 || (*score >= 10 && std::min(key.size(), k.size()) >= 6) ||
                            (*score == 1 && key.size() >= 5);
        if (!strong) {
            continue;
        }
        for (const std::string& p : pointers) {
            if (parentOf(p) == parentSchemaPointer) {
                continue; // that is didYouMean's
            }
            hits.push_back({*score == 0 ? 0u : *score >= 10 ? 1u : 2u, depthOf(p), p});
        }
    }
    std::sort(hits.begin(), hits.end());
    // At most three places that read the key itself, then at most three near ones, so a key read in many places
    // ("volumetric") still shows its relatives ("/environment/volumetricLight").
    std::size_t exactCount = 0;
    std::size_t nearCount = 0;
    for (const Hit& h : hits) {
        std::size_t& n = h.rank == 0 ? exactCount : nearCount;
        if (n < 3) {
            a.elsewhere.push_back(h.pointer);
            ++n;
        }
    }

    for (const std::string& c : candidates) {
        if (a.validKeys.size() == kMaxValidKeys) {
            a.validKeysTruncated = true;
            break;
        }
        a.validKeys.push_back(c);
    }

    // An example: the block the key itself is, when it has a guide (it was written in the wrong place); else the
    // object's own guide (a typo); else the first near place with one, or its block's.
    const auto isExact = [&](const std::string& p) { return lower(lastTokenOf(p)) == lower(key); };
    const auto exampleFrom = [&](bool exact) {
        for (const std::string& p : a.elsewhere) {
            if (isExact(p) != exact) {
                continue;
            }
            if (const BlockGuide* eg = guideFor(p)) {
                a.example = json{{"pointer", writablePointer(p)}, {"value", eg->example}};
                return;
            }
            if (const BlockGuide* pg = guideFor(parentOf(p)); !exact && pg != nullptr && !parentOf(p).empty()) {
                a.example = json{{"pointer", writablePointer(parentOf(p))}, {"value", pg->example}};
                return;
            }
        }
    };
    exampleFrom(true);
    if (a.example.is_null()) {
        if (const BlockGuide* g = guideFor(parentSchemaPointer); g != nullptr && !parentSchemaPointer.empty()) {
            a.example = json{{"pointer", parentDocPointer}, {"value", g->example}};
        }
    }
    if (a.example.is_null()) {
        exampleFrom(false);
    }

    std::string m = fmt::format("'{}' is not a key the engine reads {}.", key, where(parentDocPointer));
    if (!a.didYouMean.empty()) {
        m += fmt::format(" Did you mean {}?", quotedList(a.didYouMean));
    }
    std::vector<std::string> exact;
    std::vector<std::string> related;
    for (const std::string& p : a.elsewhere) {
        (lower(lastTokenOf(p)) == lower(key) ? exact : related).push_back(p);
    }
    if (!exact.empty()) {
        m += fmt::format(" '{}' is read at {}, not here.", key, quotedList(exact, ""));
    }
    if (!related.empty() && a.didYouMean.empty()) {
        m += fmt::format(" Related keys elsewhere: {}.", plainList(related));
    }
    if (a.didYouMean.empty() && a.elsewhere.empty() && !a.validKeys.empty()) {
        m += fmt::format(" The keys {}: {}{}.", parentDocPointer.empty() ? "at the top level" : "here",
                         plainList(a.validKeys), a.validKeysTruncated ? ", ..." : "");
    }
    if (a.example.is_object()) {
        m += fmt::format(" A minimal example at {}: {}.", a.example.at("pointer").get<std::string>(),
                         a.example.at("value").dump());
    }
    m += fmt::format(" The API refuses an unknown key rather than drop it silently; document.schema {{pointer: \"{}\"}} "
                     "lists every key there with its type.",
                     parentSchemaPointer);
    a.message = std::move(m);
    return a;
}

std::string typeOf(const json& root, const json& frag, int depth = 0) {
    if (!frag.is_object() || depth > 8) {
        return "any";
    }
    if (frag.value("x-avgen-untyped", false)) {
        return "object (not typed here; see document.schema on it)";
    }
    if (const json* target = resolveSchemaRef(root, frag)) {
        return typeOf(root, *target, depth + 1);
    }
    if (const auto any = frag.find("anyOf"); any != frag.end() && any->is_array()) {
        std::vector<std::string> forms;
        for (const json& f : *any) {
            forms.push_back(typeOf(root, f, depth + 1));
        }
        std::string out;
        for (std::size_t i = 0; i < forms.size(); ++i) {
            out += (i == 0 ? "" : " | ") + forms[i];
        }
        return out;
    }
    if (frag.contains("const")) {
        return frag.at("const").dump();
    }
    const auto type = frag.find("type");
    if (type == frag.end()) {
        return "any";
    }
    if (type->is_array()) {
        std::string out;
        for (const json& t : *type) {
            out += (out.empty() ? "" : "|") + t.get<std::string>();
        }
        return out;
    }
    const std::string t = type->get<std::string>();
    if (t == "array") {
        const std::string item = frag.contains("items") ? typeOf(root, frag.at("items"), depth + 1) : "any";
        const bool simple = item.find(' ') == std::string::npos;
        if (frag.contains("minItems") && frag.value("minItems", -1) == frag.value("maxItems", -2)) {
            return simple ? fmt::format("{}[{}]", item, frag.at("minItems").get<int>())
                          : fmt::format("array of {} {}", frag.at("minItems").get<int>(), item);
        }
        return simple ? item + "[]" : "array of " + item;
    }
    return t;
}

std::string typeOfValue(const json& v) {
    if (v.is_boolean()) return "boolean";
    if (v.is_number_integer()) return "integer";
    if (v.is_number()) return "number";
    if (v.is_string()) return "string";
    if (v.is_array()) {
        if (!v.empty() && std::all_of(v.begin(), v.end(), [](const json& x) { return x.is_number(); })) {
            return fmt::format("number[{}]", v.size());
        }
        return "array";
    }
    if (v.is_object()) return "object";
    return "any";
}

} // namespace

// ---- the guide table ------------------------------------------------------------------------------------------------

const std::vector<BlockGuide>& blockGuides() {
    static const std::vector<BlockGuide> guides = [] {
        std::vector<BlockGuide> g;
        const json lobeA = json{{"c", {0.0, 40.0, -120.0}}, {"r", 20.0}};
        const json lobeB = json{{"c", {22.0, 44.0, -128.0}}, {"r", 14.0}, {"scale", {1.4, 0.6, 1.0}}};
        const json light = json{{"name", "key"},
                                {"type", "directional"},
                                {"direction", {-0.4, -1.0, -0.35}},
                                {"intensity", 3.0},
                                {"castsShadow", true},
                                {"volumetric", 1.0}};
        const json floor = json{{"name", "floor"},
                                {"kind", "procedural"},
                                {"procedural",
                                 {{"source", {{"kind", "box"}, {"size", {40.0, 0.2, 40.0}}}},
                                  {"distribution", {{"kind", "single"}}},
                                  {"material", {{"baseColor", {0.3, 0.3, 0.32}}, {"roughness", 0.8}}}}}};
        g.push_back(BlockGuide{
            "",
            "A scene document. A basic test scene is a floor node, a light that casts shadows, clouds (the top-level "
            "`clouds`, with lobes) and volumetric light (environment.volumetricLight, lit air from "
            "environment.volumeDensity, and each light's `volumetric`).",
            json{{"nodes", json::array({floor})},
                 {"lights", json::array({light})},
                 {"environment", {{"volumeDensity", 0.004}, {"volumetricLight", {{"enabled", true}}}}},
                 {"clouds", {{"lobes", json::array({lobeA, lobeB})}}}},
            {},
            json::object()});
        g.push_back(BlockGuide{
            "/lights/*",
            "A light, one entry of the scene's `lights` array. `name` is required and unique; `type` is directional "
            "(the default), point, spot, rect, disk, tube or sphere. Shadows are `castsShadow: true`. `volumetric` "
            "(a number, 1 = it lights the air as much as surfaces) is how much it scatters into volumetric light.",
            light,
            {"lights[", "'lights'"},
            json::object()});
        g.push_back(BlockGuide{
            "/clouds",
            "Volumetric clouds: the top-level scene key `clouds` (not under environment or sky), an object. It needs "
            "`lobes`, an array of lobes, each {\"c\": [x, y, z] (center, meters), \"r\": radius (meters)}; or a lobes "
            "file path; or a `sea` layer instead. Every other key has a default.",
            json{{"lobes", json::array({lobeA, lobeB})}},
            {"clouds:", "'clouds'"},
            json{{"lobes", "Required unless there is a `sea`: an array of lobes ({c: [x, y, z], r}), or a lobes file path"},
                 {"farLobes", "An array of lobes drawn as distant cloud"},
                 {"masses", "With a lobes file of named masses: the mass names to use"},
                 {"sea", "A cloud sea layer {base, top, coverage, density, ...} instead of (or as well as) lobes"},
                 {"glows", "Lights inside the clouds: [{position: [x, y, z], color, radius, intensity}]"},
                 {"beams", "Searchlight beams: [{origin: [x, y, z], count, yaw, elevation, length, color, ...}]"},
                 {"halo", "A halo around a light behind the clouds: {direction, color, radius, intensity}"},
                 {"bobs", "Bobbing formations: [{name, amplitude: [x, y, z], period, phase}]"},
                 {"wisps", "Low wisps: {base, top, density, coverage, zones, layers, ...}"}}});
        g.push_back(BlockGuide{
            "/clouds/lobes/*",
            "One cloud lobe, a soft ellipsoid: `c` (center, [x, y, z] in meters) and `r` (radius in meters, > 0) are "
            "required; `scale` [x, y, z] (each > 0), `density` 0..1, `soft` (0, 1] and `erode` 0..1 are optional.",
            lobeA,
            {"clouds: a lobe"},
            json{{"c", "Required: the center, [x, y, z] in meters"},
                 {"r", "Required: the radius in meters, > 0"},
                 {"scale", "[x, y, z], each > 0: stretches the lobe"},
                 {"density", "0..1"},
                 {"soft", "(0, 1]: edge softness as a fraction of the radius"},
                 {"erode", "0..1: this lobe's share of the block's erosion"},
                 {"bob", "The name of a bobbing formation (clouds.bobs) it rides"}}});
        g.push_back(BlockGuide{
            "/environment/volumetricLight",
            "Volumetric light (light shafts), environment.volumetricLight: {\"enabled\": true} lights the environment's "
            "own air. The air is environment.volumeDensity (0 by default: raise it, e.g. 0.004, or there is nothing to "
            "light); each light's `volumetric` scales how much it scatters, and its `castsShadow` gives the shafts their "
            "shadows. There is no top-level `volumetric` key.",
            json{{"enabled", true}, {"distance", 200.0}},
            {"environment.volumetricLight"},
            json::object()});
        g.push_back(BlockGuide{
            "/environment",
            "The environment: sky, fog, the air and its lighting, shadows. A value with a parameter (scene/*, env/sky/*) "
            "is better changed with environment.set or parameter.set. Volumetric light is environment.volumetricLight; "
            "clouds are not here (they are the top-level `clouds`).",
            json{{"volumeDensity", 0.004}, {"volumetricLight", {{"enabled", true}}}},
            {"environment"},
            json::object()});
        return g;
    }();
    return guides;
}

const BlockGuide* guideFor(std::string_view schemaPointer) {
    for (const BlockGuide& g : blockGuides()) {
        if (g.pointer == schemaPointer) {
            return &g;
        }
    }
    return nullptr;
}

json blockDefaults(std::string_view schemaPointer) {
    if (schemaPointer == "/lights/*") {
        return scene::Composition::authoredLightDefaultsJson();
    }
    if (schemaPointer == "/clouds") {
        json d = scene::Clouds{}.toJson();
        d.erase("lobes");
        return d;
    }
    if (schemaPointer == "/clouds/lobes/*") {
        const scene::CloudLobe l{};
        return json{{"scale", {l.scale.x, l.scale.y, l.scale.z}}, {"density", l.density}, {"soft", l.soft}, {"erode", l.erode}};
    }
    if (schemaPointer == "/environment/volumetricLight") {
        const scene::VolumetricLight v{};
        return json{{"enabled", v.enabled},
                    {"distance", v.distance},
                    {"intensity", v.intensity},
                    {"cloudDepth", v.cloudDepth},
                    {"region", {{"shape", "none"}}}};
    }
    return nullptr;
}

std::string schemaPointerOf(const json& schemaRoot, std::string_view docPointer) {
    std::vector<const json*> views;
    allViews(schemaRoot, schemaRoot, views);
    std::string out;
    for (const std::string& t : tokensOf(docPointer)) {
        const json* child = (views.empty() || untypedIn(views)) ? nullptr : childOf(views, t);
        const bool item = child != nullptr ? !keysIn(views).contains(t) && isIndex(t) : isIndex(t);
        out += "/" + (item ? std::string("*") : escapeToken(t));
        views.clear();
        if (child != nullptr) {
            allViews(schemaRoot, *child, views);
        }
    }
    return out;
}

// ---- refusal advice -------------------------------------------------------------------------------------------------

KeyAdvice unknownKeyAdvice(const json& schemaRoot, const json& doc, const std::string& pointer) {
    const std::vector<std::string> tokens = tokensOf(pointer);
    if (tokens.empty()) {
        return {};
    }
    const std::string key = tokens.back();
    std::vector<const json*> views;
    schemaViews(schemaRoot, schemaRoot, doc, views);
    const json* value = &doc;
    std::string parentDoc;
    for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
        const std::string& t = tokens[i];
        const json* child = childOf(views, t);
        const json* next = nullptr;
        if (value->is_object() && value->contains(t)) {
            next = &value->at(t);
        } else if (value->is_array() && isIndex(t) && t != "*" && t != "-" && std::stoul(t) < value->size()) {
            next = &(*value)[std::stoul(t)];
        }
        parentDoc += "/" + escapeToken(t);
        views.clear();
        if (child == nullptr || next == nullptr) {
            break;
        }
        schemaViews(schemaRoot, *child, *next, views);
        value = next;
    }
    return adviceFor(schemaRoot, keysIn(views), key, parentDoc, schemaPointerOf(schemaRoot, parentDoc));
}

LoaderAdvice loaderAdvice(std::string_view message) {
    LoaderAdvice out;
    std::string_view m = message;
    // "scene file '<path>': " says which file; a patched document has none.
    if (m.starts_with("scene file '")) {
        if (const std::size_t end = m.find("': "); end != std::string_view::npos) {
            const std::string_view path = m.substr(12, end - 12);
            m.remove_prefix(end + 3);
            if (!path.empty()) {
                out.message = fmt::format("scene file '{}': ", path);
            }
        }
    }
    out.message += std::string(m);
    const BlockGuide* best = nullptr;
    std::size_t bestLength = 0;
    for (const BlockGuide& g : blockGuides()) {
        for (const std::string& p : g.loaderPrefixes) {
            if (m.starts_with(p) && p.size() > bestLength) {
                best = &g;
                bestLength = p.size();
            }
        }
    }
    if (best == nullptr) {
        return out;
    }
    const std::size_t star = best->pointer.find("/*");
    out.pointer = star == std::string::npos ? best->pointer : best->pointer.substr(0, star);
    out.shape = best->summary;
    // The example is the whole block when the guide is for a part of one (a lobe): the refused patch was adding the
    // block, so a value for the part would have nowhere to go.
    const BlockGuide* block = best;
    for (std::string up = parentOf(best->pointer); !up.empty(); up = parentOf(up)) {
        if (up.find('*') == std::string::npos) {
            if (const BlockGuide* g = guideFor(up)) {
                block = g;
                break;
            }
        }
    }
    out.example = json{{"pointer", writablePointer(block->pointer)}, {"value", block->example}};
    if (!out.message.empty() && out.message.back() != '.') {
        out.message += '.';
    }
    out.message += fmt::format(" {} A minimal example at {}: {}. document.schema {{pointer: \"{}\"}} lists every key.",
                               best->summary, out.example.at("pointer").get<std::string>(),
                               out.example.at("value").dump(), best->pointer);
    return out;
}

// ---- document.schema ------------------------------------------------------------------------------------------------

std::optional<json> describeSchemaAt(const json& schemaRoot, std::string_view pointer, bool withGuides, KeyAdvice* advice) {
    std::vector<const json*> views;
    allViews(schemaRoot, schemaRoot, views);
    std::string schemaPointer;
    std::string docSoFar;
    bool untypedBelow = false;
    for (const std::string& t : tokensOf(pointer)) {
        if (untypedBelow || untypedIn(views)) {
            untypedBelow = true; // inside a block the schema does not type: only a guide can say more
            schemaPointer += "/" + (isIndex(t) ? std::string("*") : escapeToken(t));
            continue;
        }
        const json* child = childOf(views, t);
        if (child == nullptr) {
            if (advice != nullptr) {
                *advice = adviceFor(schemaRoot, keysIn(views), t, docSoFar, schemaPointer);
            }
            return std::nullopt;
        }
        const bool item = !keysIn(views).contains(t) && isIndex(t);
        schemaPointer += "/" + (item ? std::string("*") : escapeToken(t));
        docSoFar += "/" + escapeToken(t);
        views.clear();
        allViews(schemaRoot, *child, views);
    }
    const BlockGuide* guide = withGuides ? guideFor(schemaPointer) : nullptr;
    bool guidedArray = false;
    if (untypedBelow && guide == nullptr && withGuides) {
        if (const BlockGuide* items = guideFor(schemaPointer + "/*")) {
            guidedArray = true; // "/clouds/lobes": an array whose entries a guide describes
            guide = items;
        } else if (const BlockGuide* parent = guideFor(parentOf(schemaPointer));
                   parent != nullptr && !parent->keys.empty() && !parent->keys.contains(lastTokenOf(schemaPointer))) {
            if (advice != nullptr) {
                std::set<std::string> keys;
                for (const auto& [k, _] : parent->keys.items()) {
                    keys.insert(k);
                }
                *advice = adviceFor(schemaRoot, keys, lastTokenOf(schemaPointer), parentOf(schemaPointer),
                                    parentOf(schemaPointer));
            }
            return std::nullopt;
        }
    }

    json out{{"pointer", schemaPointer}};
    if (guidedArray) {
        out["array"] = true;
        out["itemPointer"] = guide->pointer;
        schemaPointer = guide->pointer;
    }
    // An array: describe its items, and say so.
    bool array = guidedArray;
    for (const json* v : views) {
        if (array) {
            break;
        }
        if (v->value("type", std::string{}) == "array" && v->contains("items") && v->at("items").is_object()) {
            array = true;
            const json* items = &v->at("items"); // in the schema document, which outlives `views`
            out["array"] = true;
            out["itemPointer"] = schemaPointer + "/*";
            schemaPointer += "/*";
            views.clear();
            allViews(schemaRoot, *items, views);
            if (withGuides) {
                guide = guideFor(schemaPointer);
            }
            break;
        }
    }
    (void)array;
    out["pointer"] = schemaPointer; // an array's items
    std::string description;
    for (const json* v : views) {
        if (description.empty() && v->contains("description") && v->at("description").is_string()) {
            description = v->at("description").get<std::string>();
        }
    }
    const bool untyped = untypedBelow || untypedIn(views);
    out["type"] = untyped ? std::string("object") : typeOf(schemaRoot, *views.front());
    if (!description.empty()) {
        out["description"] = description;
    }
    out["typedBySchema"] = !untyped;

    std::set<std::string> required;
    for (const json* v : views) {
        if (const auto r = v->find("required"); r != v->end() && r->is_array()) {
            for (const json& k : *r) {
                required.insert(k.get<std::string>());
            }
        }
    }
    const json defaults = withGuides ? blockDefaults(schemaPointer) : json();
    json keys = json::array();
    std::set<std::string> listed;
    for (const json* v : views) {
        const auto props = v->find("properties");
        if (props == v->end() || !props->is_object()) {
            continue;
        }
        for (const auto& [k, frag] : props->items()) {
            if (!listed.insert(k).second) {
                continue;
            }
            std::vector<const json*> fv;
            allViews(schemaRoot, frag, fv);
            json e{{"key", k}, {"type", typeOf(schemaRoot, frag)}};
            for (const json* f : fv) {
                for (const char* field : {"description", "enum", "minimum", "maximum"}) {
                    if (!e.contains(field) && f->contains(field)) {
                        e[field] = f->at(field);
                    }
                }
            }
            if (required.contains(k)) {
                e["required"] = true;
            }
            if (defaults.is_object() && defaults.contains(k)) {
                e["default"] = defaults.at(k);
            }
            keys.push_back(std::move(e));
        }
    }
    if (guide != nullptr) {
        // An untyped block's keys come from its guide and its defaults.
        for (const auto& [k, d] : guide->keys.items()) {
            if (!listed.insert(k).second) {
                continue;
            }
            json e{{"key", k}, {"description", d}};
            if (d.get<std::string>().starts_with("Required")) {
                e["required"] = true;
                required.insert(k);
            }
            if (defaults.is_object() && defaults.contains(k)) {
                e["type"] = typeOfValue(defaults.at(k));
                e["default"] = defaults.at(k);
            }
            keys.push_back(std::move(e));
        }
        if (defaults.is_object()) {
            for (const auto& [k, d] : defaults.items()) {
                if (listed.insert(k).second) {
                    keys.push_back(json{{"key", k}, {"type", typeOfValue(d)}, {"default", d}});
                }
            }
        }
    }
    std::sort(keys.begin(), keys.end(), [](const json& a, const json& b) {
        const bool ra = a.value("required", false);
        const bool rb = b.value("required", false);
        return ra != rb ? ra : a.at("key").get<std::string>() < b.at("key").get<std::string>();
    });
    out["keys"] = std::move(keys);
    out["required"] = json(std::vector<std::string>(required.begin(), required.end()));
    if (guide != nullptr) {
        out["summary"] = guide->summary;
        out["example"] = json{{"pointer", writablePointer(guide->pointer)}, {"value", guide->example}};
    }
    if (defaults.is_object()) {
        out["defaults"] = defaults;
    }
    if (untyped && guide == nullptr) {
        out["note"] = "The schema does not type this block: the engine reads it, and the scene loader refuses a bad "
                      "value with a message that names the key.";
    }
    return out;
}

std::vector<std::string> nearKeys(const std::vector<std::string>& candidates, const std::string& key) {
    std::vector<std::pair<std::size_t, std::string>> near;
    for (const std::string& c : candidates) {
        if (const auto score = closeness(key, c)) {
            near.emplace_back(*score, c);
        }
    }
    std::sort(near.begin(), near.end());
    std::vector<std::string> out;
    out.reserve(near.size());
    for (auto& [_, c] : near) {
        out.push_back(std::move(c));
    }
    return out;
}

} // namespace avgen::api
