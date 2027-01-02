// ADR-2152: the project document's typing table (`schemas/avgen-project.schema.json`).
//
// One entry per key of `kProjectKeys` (`app::Engine::projectFileKeys()`), and per key of the route and
// processor-chain lists (`params::routeFileKeys`, `params::chainFileKeys`). Each was typed by reading
// `Engine::loadProject`, `params::loadProject`, `routeFromJson`, `chainFromJson` and
// `RenderSettings::fromJson`; a block the Engine API PoC does not need is `x-avgen-untyped`.
//
// Every project entry is written back: a key in `kProjectKeys` is this build's to write or to leave
// out (ADR-2132), and a key outside it is kept verbatim.

#include "api/schema_types.hpp"

#include "app/engine.hpp"
#include "app/render_settings.hpp"
#include "audio/source_role.hpp"
#include "params/serialization.hpp"

#include <string>
#include <vector>

namespace avgen::api {
namespace {

using namespace typing;

void add(std::vector<TypingEntry>& out, std::string pointer, json fragment) {
    out.push_back({std::move(pointer), std::move(fragment), true, {}});
}

std::vector<std::string> keysOf(std::span<const std::string_view> keys) { return {keys.begin(), keys.end()}; }

void rootEntries(std::vector<TypingEntry>& e) {
    add(e, "/format", constant(params::kProjectFormatName));
    add(e, "/version",
        range(integer("Older versions are migrated in memory; a newer one is refused."), 1,
              params::kProjectFormatVersion));
    add(e, "/app", described(object({{"name", string()}, {"version", string()}}, "drop"),
                             "The writer's stamp, replaced on every save (api::version())."));
    add(e, "/parameters",
        described(json{{"type", "object"}, {"additionalProperties", true}},
                  "Overrides of registered parameters, path -> value (ADR-2132). A path no parameter answers is kept "
                  "for the next save. Paths come from parameter.search."));
    add(e, "/routes", arrayOf(ref("route"), "Modulation routes: a signal driving a parameter."));
    add(e, "/sources", untyped("Derived signals."));
    add(e, "/presets", untyped());
    add(e, "/shaders", untyped("Shader layers; each `path` is an asset reference."));
    add(e, "/timeline", untyped("Parameter automation."));
    add(e, "/assets", ref("assets"));
    for (const char* key : {"autoDirector", "songPlan", "directingPlans", "directingEvaluations", "cameraAimFollow",
                            "cameraContinuousTake", "cameraShotSpans", "parkedDirector"}) {
        add(e, std::string("/") + key, untyped("Director state."));
    }
    add(e, "/effects", untyped("The session's effects, over the scene's (ADR-702)."));
    add(e, "/heroes", untyped("The session's heroes, when they differ from the scene file's."));
    add(e, "/sceneNodes",
        described(object({{"added", arrayOf(ref("node"), "Nodes added in the session, as a scene file writes them.")},
                           {"removed", arrayOf(string(), "Names of scene-file nodes removed in the session.")}},
                          "drop"),
                  "ADR-330: the node edits a project makes to the scene file it names by path."));
    add(e, "/lights", untyped("The session's authored lights, when they differ from the scene file's."));
    for (const char* key : {"cameraDirection", "staging", "states", "director", "worldMacros",
                            "composition"}) {
        add(e, std::string("/") + key, untyped());
    }
    add(e, "/palette",
        untyped("Named sets of colors and the parameters they color (ADR-1043): {states: [{name, colors: {role: [r, g, b]}}], "
                "bindings: [{role, target}], selector: {select, transition, hold, lock, advance}}. With `selector` the state is chosen "
                "whole by palette/select (a number from 0) and fades over palette/transition seconds; a route may move it."));
    add(e, "/performControls",
        described(arrayOf(object({{"parameter", string("The parameter it moves: one number.")},
                                  {"label", string("Its name on the page.")},
                                  {"as", oneOfNames(std::vector<std::string>{"slider", "switch", "button", "choices"},
                                                    "Default slider. A button is 1 while it is held down and 0 otherwise.")},
                                  {"choices", arrayOf(object({{"name", string()}, {"value", number()}}, "refuse"))}},
                                 "refuse")),
                  "ADR-3421: the project's own controls on the Perform page, in order, at most 32. What is moved there is not undone, "
                  "is kept in a take, and is asked about when the show ends."));
    {
        // Only what an actor's clip cue holds is described; every other key of the block is still open.
        const auto open = [](json properties) { return json{{"type", "object"}, {"properties", std::move(properties)}}; };
        const json cue = described(
            open({{"time", number("The timeline second the clip starts at.")},
                  {"clip", string("A clip name on the node's model. Empty: the model is left alone from here.")},
                  {"speed", number("Playback rate; 1 is the clip's own.")},
                  {"blend", number("Seconds to blend into the cue; 0 is a cut, negative the body's own blend.")},
                  {"playback", oneOfNames(std::vector<std::string>{"auto", "loop", "once"})},
                  {"offset", number("Where in the clip it starts, in seconds.")},
                  {"then", string("After a clip played once: gait (back to what it was doing) or another clip's name.")},
                  {"adjust", oneOfNames(std::vector<std::string>{"fit", "height", "final"},
                                        "What the scene may change in the clip's pose. fit (default): the node's pose layers "
                                        "all apply. height: only the feet move, up and down to the ground's height. final: "
                                        "nothing, the clip's joints are drawn as they are.")},
                  {"contacts", arrayOf(open({{"from", number()}, {"to", number()}, {"joint", string()},
                                             {"point", arrayOf(number(), "Where on the joint, in its own space.")},
                                             {"part", string("What contact answers call it; absent, from the joint's name.")},
                                             {"with", described(json{{"type", "object"}}, "The other: actor (its id), joint and point; or node, a thing of the scene.")},
                                             {"carry", described(json{{"type", "boolean"}},
                                                                 "With a node: from the touch until `to` the thing goes with the joint, and stays where that leaves it.")},
                                             {"release", described(json{{"x-avgen-untyped", true}},
                                                                   "With carry: what the thing does once let go. fall: it leaves with the hand's speed, falls, bounces a little and "
                                                                   "comes to rest. Or an object: to ([x, y, z] in the scene, where a throw first comes down; without it, it falls), height "
                                                                   "(meters a throw rises over the hand), bounce (0 to 1, default 0.25), spin (turns a second, forwards). Only against what "
                                                                   "stays where it is; in water it sinks.")}}),
                                       "Contacts the clip was made to make, in the clip's own seconds. performance.actor writes "
                                       "them, on one of the two actors.")}}),
            "One clip on a moving body's track.");
        json sequence = open({{"actors", arrayOf(open({{"id", string()},
                                                       {"node", string("The scene node this track moves.")},
                                                       {"clips", arrayOf(cue)}}))}});
        sequence["x-avgen-untyped"] = true;
        add(e, "/sequence", described(std::move(sequence), "The piece: shots, actors, overlays, markers and tracks "
                                                           "(docs/sequencer.md). Only an actor's clips are described."));
    }
    add(e, "/render", ref("render"));
    {
        json treatments = oneOfNames(std::vector<std::string>{"full", "reduced", "standin", "hidden"});
        static_cast<void>(treatments);
        json features = described(object(json::object(), "drop"),
                                  "Per heavy feature id (clouds, astral, ecosystem, volume, volumetricLight, shadows, "
                                  "motionBlurDof, crowd, city), its treatment in the editor's Draft view: full, reduced, "
                                  "standin or hidden. An unknown id or treatment is one load warning and is left out.");
        add(e, "/editor",
            described(object({{"draft", object({{"features", features},
                                                {"clock", oneOfNames(std::vector<std::string>{"frozen", "ambient"},
                                                                     "The parked clock in Draft (default frozen).")}},
                                               "drop")},
                              {"timeline",
                               object({{"collapsed", arrayOf(string(), "ADR-2900: ids of the timeline "
                                                                       "groups drawn collapsed.")},
                                       {"density", oneOfNames(std::vector<std::string>{"compact", "normal", "expanded"},
                                                              "ADR-3010: this project's track height; absent: the "
                                                              "Studio setting.")},
                                       {"trackDensity", described(object(json::object(), "drop"),
                                                                  "ADR-3010: per actor id, its own track height "
                                                                  "(compact, normal or expanded).")},
                                       {"flat", described(json{{"type", "boolean"}},
                                                          "ADR-3012: the timeline shows its tracks without groups.")},
                                       {"open", arrayOf(string(), "ADR-3050: the timeline's fixed sections shown "
                                                                  "open (@params, @routes); absent: both folded.")}},
                                      "drop")}},
                             "drop"),
                      "ADR-2203: how the editor's Draft view treats this project. Never part of a final render."));
    }
    {
        // ADR-2900: the timeline's groups. A member is a one-key object, {"<kind>": "<id>"}; kinds this build draws are
        // `group`, `actor` and (ADR-3050) `param` and `route`, and any other kind is kept as it is.
        // The schema says the shape; `seq::TimelineGroups::fromJson` checks the rules (and the member's one key).
        const json member{{"type", "object"},
                          {"description", "A member: {\"group\": \"<group id>\"}, {\"actor\": \"<actor id>\"}, "
                                          "{\"param\": \"<target>[#component]\"} or "
                                          "{\"route\": \"<source>><target>[#component][~n]\"}."}};
        const json members{{"type", "array"}, {"items", member}};
        const json group{{"type", "object"},
                         {"description", "A group by id: {\"name\": ..., \"color\": \"#rrggbb\" (optional), "
                                         "\"children\": [members], \"arrangedBy\": \"agent\" (optional; absent is the owner's, "
                                         "ADR-2972), \"locked\": true (optional; ADR-3011: its tracks cannot be "
                                         "edited in the strip)}. Agents arrange groups with the timeline.* tools."}};
        add(e, "/timelineGroups",
            described(json{{"type", "object"},
                           {"properties",
                            {{"version", {{"type", "integer"}, {"minimum", 1}, {"maximum", 1}}},
                             {"root", members},
                             {"groups", group}}}},
                      "ADR-2900: how the timeline's tracks are grouped. Presentation only: playback never reads "
                      "it. Every group is listed once (by `root` or one other group), a member appears once, and a "
                      "track not listed follows the listed members at the top level."));
    }
    {
        const json field = object({{"text", string("At most 1000 characters.")},
                                   {"status", oneOfNames(std::vector<std::string>{"yours", "draft"})}},
                                  "drop");
        add(e, "/creativeDirection",
            described(object({{"world", field}, {"mood", field}, {"look", field}, {"movement", field}, {"avoid", field}},
                             "drop"),
                      "ADR-3203: five short texts (world, mood and story, look, movement, avoid), each {text, status}. "
                      "Status \"yours\" is the person's own text, from an older project; \"draft\" is an assistant's. Written only when some "
                      "field has text. Not patchable: assistants use project.set_creative_direction."));
    }
    add(e, "/approved",
        described(json{{"type", "array"},
                       {"items", object({{"id", string("\"a1\", \"a2\", ...")},
                                         {"thing", string("What is approved. At most 200 characters.")},
                                         {"words", string("What the person said. At most 1000 characters.")},
                                         {"picture", string("The picture they said it about, relative to the project.")},
                                         {"at", string("UTC, ISO 8601.")}},
                                        "drop")}},
                  "ADR-3371: what the person has approved. It locks nothing. Written only when there is an entry; undo and "
                  "rollback leave it. Not patchable: project.approve and project.withdraw_approval write it."));
    add(e, "/arrived",
        described(object({{"from", string("\"elsewhere\".")},
                          {"id", string("Random, the project's own: what a person allowed it on this Mac is kept under it.")},
                          {"session", string("Only in a copy AV Gen makes of an open project.")}},
                         "drop"),
                  "ADR-3500: the project came from someone else. Export for sharing writes it, and a save keeps it. Files outside "
                  "the project, shaders that fail the check and a sender stay off until the person allows them. Not patchable, "
                  "and no tool allows them."));
    add(e, "/songAnalysis",
        described(object({{"song", string("Hash of the song's decoded audio (32 hex characters). The block is read only "
                                          "while the loaded song has this hash.")},
                          {"durationSeconds", atLeast(number("Length of that song; every time below is inside it."), 0.0)},
                          {"beats", untyped("{source, version, confidence, basis, times, downbeats, bpm, beatsPerBar?, "
                                            "beatsPerBarNote} or {reason}.")},
                          {"sections", untyped("{source, version, confidence, basis, list: [{function, label, start, end, "
                                               "labelConfidence, startConfidence, group, occurrence, energy, density}]} "
                                               "or {reason}.")},
                          {"key", untyped("{source, version, confidence, basis, ranges: [{start, end, tonic, mode}], "
                                          "alternatives} or {reason}.")}},
                         "drop"),
                  "ADR-3204: the answers audio.use_analysis chose for the song's beats, sections and key, each with its "
                  "source and confidence. With this block the beat clock is the stored beats. Written only when present. "
                  "Not patchable: audio.use_analysis writes it."));
    add(e, "/pathtrace", untyped("ADR-366."));
    add(e, "/transport", untyped());
    add(e, "/feeds", untyped("ADR-1580: which sources feed analysis."));
    add(e, "/sonic", untyped("ADR-1020."));
    add(e, "/live", untyped("ADR-1100: the live block."));
    add(e, "/control", untyped());
    add(e, "/outputs", untyped());
    add(e, "/worldEffects", untyped("Refused at load (pre-ADR-702)."));
    add(e, "/atmosphericEffects", untyped("Refused at load (pre-ADR-702)."));
}

void routeEntries(std::vector<TypingEntry>& e) {
    const auto route = [&](const char* key, json fragment) {
        add(e, std::string("/routes/*/") + key, std::move(fragment));
    };
    route("source", string("A signal name (signal.list)."));
    route("target", string("A parameter path."));
    route("component", integer("Which component of a vector parameter; -1 for all."));
    route("amount", number());
    route("op", oneOfNames(params::modOpNames()));
    route("polarity", oneOfNames(params::polarityNames()));
    route("enabled", boolean());
    route("chain", ref("chain"));
    route("depthSource", string("ADR-900: a signal scaling the amount."));
    route("depthMin", number());
    route("depthMax", number());
    route("depthDefault", number("ADR-1570."));
    route("optional", boolean("ADR-1570."));
    route("planItem", string("ADR-924: the Director plan item that made the route."));

    const auto chain = [&](const char* key, json fragment) {
        add(e, std::string("/routes/*/chain/") + key, std::move(fragment));
    };
    chain("curve", oneOfNames(params::curveTypeNames()));
    chain("threshold", oneOfNames(params::thresholdModeNames()));
    chain("envelope", oneOfNames(params::envelopeModeNames()));
    for (const char* key : {"clampEnabled", "remapEnabled", "integrate"}) {
        chain(key, boolean());
    }
    chain("delayMs", atLeast(number("ADR-900."), 0));
    chain("normalizeSeconds", range(number("ADR-1182; 0 is off."), 0, 3600));
    chain("springHz", atLeast(number("ADR-1041; 0 is off."), 0));
    chain("springDamping", atLeast(number(), 0));
    for (const char* key : {"attackMs", "clampMax", "clampMin", "curveAmount", "decayMs", "envelopeFallPerSecond",
                            "envelopeHoldMs", "envelopeRearm", "envelopeRefractoryMs", "gain", "integrateMax",
                            "integrateMin", "normalizeFloor", "normalizeSmoothMs", "offset", "remapInMax",
                            "remapInMin", "remapOutMax", "remapOutMin", "thresholdLevel", "trendFastMs", "trendFloor",
                            "trendSeconds"}) {
        chain(key, number());
    }
}

json assetRefDef() {
    return anyOf(
        {string("A path relative to the project file (the older form, still read)."),
         json{{"type", "object"},
              {"required", {"path"}},
              {"properties",
               {{"path", string("Relative to the project file.")},
                {"size", atLeast(integer("Bytes; with sha256, relinks a moved file."), 0)},
                {"sha256", string()}}},
              {"additionalProperties", true},
              {"x-avgen-unknownKeys", "drop"}}},
        "A file the project names. A missing file is searched for under the project folder by name, size and hash.");
}

json assetsDef() {
    std::vector<std::string> roles(audio::kSourceRoleNames.begin(), audio::kSourceRoleNames.end());
    json clip = object({{"file", ref("assetRef")},
                        {"start", number("Seconds on the timeline.")},
                        {"in", number("Seconds into the file.")},
                        {"duration", number()},
                        {"gain", number()},
                        {"fadeIn", number()},
                        {"fadeOut", number()},
                        {"enabled", boolean()},
                        {"name", string()}},
                       "drop", {"file"});
    json stem = object({{"file", ref("assetRef")},
                        {"key", string("The stem's signal key: stem.<key>.*.")},
                        {"label", string()},
                        {"offset", number("Seconds.")},
                        {"role", oneOfNames(roles, "ADR-1630: what the stem is. Any other value is read as other, with a warning.")},
                        {"gainDb", number("Clamped to the analysis trim range.")}},
                       "drop", {"file"});
    json sceneRef = object({{"kind", oneOfNames(std::vector<std::string>{"orb", "gltf", "composition"},
                                                "The three kinds Engine::loadProject branches on; orb when absent.")},
                            {"path", ref("assetRef")},
                            {"inline", described(json{{"type", "object"}, {"additionalProperties", true}},
                                                 "A whole scene document (avgen-scene.schema.json).")},
                            {"base", string("With `inline`: the folder the scene's relative paths and asset://project/ "
                                            "ids resolve against; absent, the project file's folder. Written by a "
                                            "session's snapshot copies (a render's), ADR-2170.")}},
                           "drop");
    return object({{"audio", ref("assetRef")},
                   {"audioClips", arrayOf(std::move(clip), "An arrangement; wins over `audio` (never both written).")},
                   {"stems", arrayOf(std::move(stem), "ADR-1520: analysis stems.")},
                   {"scene", std::move(sceneRef)},
                   {"environment", ref("assetRef")}},
                  "drop");
}

json renderDef() {
    std::vector<std::string> outputs;
    for (const app::RenderOutputSpelling& s : app::renderOutputSpellings()) {
        outputs.emplace_back(s.name);
    }
    json props = {{"output", oneOfNames(outputs, "png is read as sequence.")},
                  {"supersample", number()},
                  {"muxAudio", boolean()}};
    for (const char* key : {"width", "height", "fps", "start", "end", "quality", "encoderThreads"}) {
        props[key] = number();
    }
    for (const char* key : {"path", "pattern", "codec", "tier", "limits", "backend"}) {
        props[key] = string();
    }
    std::string aovs = "Comma-separated, from:";
    for (const std::string_view a : app::RenderSettings::aovNames()) {
        aovs += " " + std::string(a);
    }
    props["aovs"] = string(aovs);
    return described(object(std::move(props), "drop"), "Offline render settings (RenderSettings::fromJson).");
}

} // namespace

DocumentTyping projectTyping() {
    DocumentTyping t;
    t.tableFile = "src/api/schema_types_project.cpp";
    t.keyLists = {
        {"", "", keysOf(app::Engine::projectFileKeys()), "kProjectKeys in src/app/engine_project.cpp",
         object({}, "keep", {"format", "version"})},
        {"/routes/*", "route", keysOf(params::routeFileKeys()), "kRouteKeys in src/params/serialization.cpp",
         object({}, "warn-drop", {"source", "target"})},
        {"/routes/*/chain", "chain", keysOf(params::chainFileKeys()), "kChainKeys in src/params/serialization.cpp",
         object({}, "drop")},
    };
    rootEntries(t.entries);
    routeEntries(t.entries);
    t.defs = sceneNodeDefs();
    t.defs["assetRef"] = assetRefDef();
    t.defs["assets"] = assetsDef();
    t.defs["render"] = renderDef();
    return t;
}

} // namespace avgen::api
