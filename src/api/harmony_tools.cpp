// The harmony tools (ADR-3398): the project's colours that follow the chord being played.
//
//   harmony.get      the wheels, timing and bindings, the built-in wheels, and the chord and colours now.
//   harmony.set      makes or changes it: wheels, the wheel shown, how it changes, and what it colours.
//   harmony.remove   takes it out of the project.
//
// Every edit goes through the "harmony" project block, which the transaction snapshot and Studio's edit history restore.
// Nothing here chooses or opens a MIDI input: that is the person's.

#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "api/session.hpp"
#include "api/version.hpp"
#include "app/engine.hpp"
#include "params/harmony_palette.hpp"
#include "params/parameter.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <string>
#include <vector>

namespace avgen::api {

using nlohmann::json;
namespace schema = ai::schema;
using ai::ToolErrorCode;
using ai::ToolResult;

namespace {

json vec(const glm::vec3& c) { return json::array({c.r, c.g, c.b}); }

json colorSchema(const char* what) {
    return json{{"description", what}, {"anyOf", json::array({json{{"type", "array"}, {"items", {{"type", "number"}, {"minimum", 0}}},
                                                                    {"minItems", 3}, {"maxItems", 3}},
                                                               json{{"type", "string"}}})}};
}

json bindingSchema() {
    return schema::object(
        {{"color", schema::string("Which note of the chord", {"root", "third", "fifth"})},
         {"target", schema::string("A parameter's path (parameter.search): a light's colour, a material's, the fog's, a "
                                   "shader layer's colour input shader/<layer>/<input>; or palette/role/<name>, a role of "
                                   "the project palette")},
         {"component", schema::integer("One component of the target; omit for all", 0, 2)},
         {"gain", schema::number("Multiplies the colour (above 1 for something that glows)", 0.0, 1000.0)},
         {"mode", schema::string("replace (the default) or multiply what the parameter holds", {"replace", "multiply"})}},
        {"color", "target"});
}

json settingsProperties() {
    return json{
        {"wheels",
         schema::array(schema::object({{"name", schema::string("What the person sees in the list")},
                                       {"builtIn", schema::string("A wheel that comes with AV Gen (harmony.get lists them)")},
                                       {"colors", json{{"type", "array"}, {"items", colorSchema("Linear [r, g, b], or #rrggbb")},
                                                       {"minItems", 12}, {"maxItems", 12},
                                                       {"description", "Twelve colours of your own, C first, a semitone apart"}}}}),
                       "Every wheel of the project, replacing the ones there are. Each has `builtIn` or `colors`")},
        {"wheel", schema::integer("The one shown, from 0. Also the parameter harmony/wheel, for a knob, a track or a route", 0, 63)},
        {"wheelTransition", schema::number("Seconds a change of wheel takes", 0.0, 600.0)},
        {"transition", schema::number("Seconds a change of chord takes", 0.0, 60.0)},
        {"hold", schema::number("The least seconds between two changes, so fast playing never flashes", 0.0, 600.0)},
        {"lock", schema::boolean("Stay on the colours there are, whatever is played")},
        {"idle", schema::string("When nothing is played: keep the last colours, or go to the `rest` ones, which it then needs", {"keep", "rest"})},
        {"idleAfter", schema::number("Seconds of silence before it goes to rest", 0.0, 3600.0)},
        {"rest", json{{"type", "array"}, {"items", colorSchema("Linear [r, g, b], or #rrggbb")}, {"minItems", 3},
                      {"maxItems", 3}, {"description", "Root, third and fifth at rest"}}},
        {"source", schema::string("What the chord is found in. notes: the keyboard, or the project's MIDI file", {"notes"})},
        {"bindings", schema::array(bindingSchema(), "Everything it colours, replacing what it coloured")},
        {"bind", schema::array(bindingSchema(), "Add these to what it colours; one on the same target and component is replaced")},
        {"unbind", schema::array(schema::string("A target"), "Stop colouring these targets")}};
}

ai::ToolAnnotations edits(bool destructive) {
    ai::ToolAnnotations a;
    a.mutatesProject = true;
    a.undoable = true;
    a.destructive = destructive;
    a.requiresMainThread = true;
    a.executionClass = ai::ExecutionClass::Rebind;
    return ai::withLive(a, ai::LiveShow::Never, "it changes what the audience's hardware and music drive");
}

// Null when there is none: the block, and what cannot be coloured in this scene.
json describe(app::Engine& engine) {
    json missing = json::array();
    for (const params::HarmonyBinding& b : engine.harmony().bindings) {
        if (b.target.starts_with(params::kPaletteRoleTarget)) {
            const std::string role = b.target.substr(params::kPaletteRoleTarget.size());
            const auto& bound = engine.palette().bindings;
            if (std::none_of(bound.begin(), bound.end(), [&](const params::PaletteBinding& p) { return p.role == role; })) {
                missing.push_back(b.target);
            }
        } else if (engine.params().find(b.target) == nullptr) {
            missing.push_back(b.target);
        }
    }
    return json{{"harmony", engine.projectBlock("harmony")}, {"missingTargets", std::move(missing)}};
}

json outputSchema(json more) {
    json properties{{"harmony", json{{"type", json::array({"object", "null"})}, {"additionalProperties", true},
                                     {"description", "The project's harmony block, null when it has none"}}},
                    {"missingTargets", schema::array(schema::string("A path"),
                                                     "Targets nothing in this scene answers to: they colour nothing")}};
    properties.update(more);
    return schema::object(std::move(properties), {"harmony", "missingTargets"});
}

ToolResult get(const json&, ai::ToolContext& ctx) {
    app::Engine& engine = ctx.engine();
    json out = describe(engine);
    json builtIn = json::array();
    for (const params::BuiltInWheel& b : params::builtInWheels()) {
        builtIn.push_back(json{{"id", b.id}, {"name", b.name}, {"about", b.about}});
    }
    out["builtInWheels"] = std::move(builtIn);
    const params::HarmonyPalette& harmony = engine.harmony();
    json now = nullptr;
    if (!harmony.empty()) {
        if (engine.playingApart() && !engine.personReading() && engine.harmonyPlayed()) {
            now = "held back: live input"; // ADR-3342
        } else {
            const sonic::Chord& chord = harmony.state().chord;
            now = json{{"chord", chord.root < 0 ? json(nullptr)
                                                : json(fmt::format("{} {}", sonic::pitchClassName(chord.root),
                                                                   chord.minor() ? "minor" : "major"))},
                       {"confidence", chord.confidence},
                       {"root", vec(harmony.color(params::HarmonyColor::Root))},
                       {"third", vec(harmony.color(params::HarmonyColor::Third))},
                       {"fifth", vec(harmony.color(params::HarmonyColor::Fifth))}};
        }
    }
    out["now"] = std::move(now);
    return ToolResult::ok(std::move(out), harmony.empty() ? "no harmony in this project"
                                                          : fmt::format("{} wheel(s), {} binding(s)", harmony.wheels.size(),
                                                                        harmony.bindings.size()));
}

ToolResult set(const json& args, ai::ToolContext& ctx) {
    app::Engine& engine = ctx.engine();
    json block = engine.projectBlock("harmony");
    const bool made = !block.is_object();
    if (made) {
        block = json{{"wheels", json::array({json{{"builtIn", "fifths"}}})}};
    }
    for (const char* key : {"source", "wheels", "wheel", "wheelTransition", "transition", "hold", "lock", "idle", "idleAfter",
                            "rest", "bindings"}) {
        if (args.contains(key)) {
            block[key] = args.at(key);
        }
    }
    if (args.contains("wheels") && !args.contains("wheel") && args.at("wheels").is_array() && !made &&
        block.value("wheel", 0) >= static_cast<int>(args.at("wheels").size())) {
        block["wheel"] = 0;
    }
    json& bindings = block["bindings"];
    if (!bindings.is_array()) {
        bindings = json::array();
    }
    for (const json& target : args.value("unbind", json::array())) {
        const auto same = [&](const json& b) { return b.value("target", json()) == target; };
        if (std::none_of(bindings.begin(), bindings.end(), same)) {
            return ToolResult::failure(ToolErrorCode::NotFound, fmt::format("the harmony does not colour {}", target.dump()),
                                       "harmony.get lists what it colours; nothing was changed", json{{"field", "unbind"}});
        }
        bindings.erase(std::remove_if(bindings.begin(), bindings.end(), same), bindings.end());
    }
    for (const json& b : args.value("bind", json::array())) {
        const auto same = [&](const json& o) {
            return o.value("target", json()) == b.value("target", json()) && o.value("component", -1) == b.value("component", -1);
        };
        if (const auto at = std::find_if(bindings.begin(), bindings.end(), same); at != bindings.end()) {
            *at = b;
        } else {
            bindings.push_back(b);
        }
    }
    // A target that is wrong is said now; one the project already had and this scene lacks stays.
    for (const char* key : {"bindings", "bind"}) {
        for (const json& b : args.value(key, json::array())) {
            const std::string target = b.value("target", std::string{});
            if (!target.starts_with(params::kPaletteRoleTarget) && engine.params().find(target) == nullptr) {
                return ToolResult::failure(ToolErrorCode::NotFound, fmt::format("there is no parameter '{}'", target),
                                           "parameter.search finds a colour's path; nothing was changed", json{{"field", key}});
            }
        }
    }
    if (auto r = engine.applyProjectBlocks({{"harmony", block}}); !r) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments, r.error().message, "nothing was changed");
    }
    ctx.changes().note("harmony", made ? "made" : "changed");
    return ToolResult::ok(describe(engine), made ? "the project's colours follow the chord played" : "harmony changed");
}

ToolResult remove(const json&, ai::ToolContext& ctx) {
    app::Engine& engine = ctx.engine();
    const bool there = !engine.harmony().empty();
    if (there) {
        if (auto r = engine.applyProjectBlocks({{"harmony", nullptr}}); !r) {
            return ToolResult::failure(ToolErrorCode::InvalidArguments, r.error().message, "nothing was changed");
        }
        ctx.changes().note("harmony", "removed");
    }
    return ToolResult::ok(json{{"removed", there}}, there ? "harmony removed" : "there was none");
}

void addTool(ai::ToolRegistry& registry, const char* name, const char* title, std::string description, json input,
             json output, ai::ToolAnnotations annotations, ToolResult (*run)(const json&, ai::ToolContext&)) {
    ai::Tool tool;
    tool.definition.name = name;
    tool.definition.title = title;
    tool.definition.description = std::move(description);
    tool.definition.inputSchema = std::move(input);
    tool.definition.outputSchema = std::move(output);
    tool.definition.annotations = std::move(annotations);
    tool.definition.since = kApiLevel;
    tool.execute = run;
    registry.add(std::move(tool));
}

} // namespace

void registerHarmonyTools(ai::ToolRegistry& registry) {
    ai::ToolAnnotations reads;
    reads.readOnly = true;
    reads.idempotent = true;
    reads.requiresMainThread = true;
    addTool(registry, "harmony.get", "Read the harmony colours",
            "The colours that follow the chord being played: the project's 12-colour wheels, how they change, what they "
            "colour, the wheels that come with AV Gen, and the chord and its three colours now.",
            schema::object(json::object()),
            outputSchema({{"builtInWheels", schema::array(schema::object(json::object(), {}, true), "{id, name, about}")},
                          {"now", json{{"type", json::array({"object", "string", "null"})}, {"additionalProperties", true},
                                       {"description", "{chord, confidence, root, third, fifth}; held back while the person "
                                                       "plays and an assistant works"}}}}),
            ai::withLive(reads, ai::LiveShow::Safe), get);
    addTool(registry, "harmony.set", "Colour the scene by harmony",
            "Make the project's colours follow the chord being played, or change how they do. A wheel has one colour for each "
            "of the twelve notes; the root, third and fifth of the chord held pick three of them, and `bind` puts those on "
            "lights, materials, fog, shader layer inputs or palette roles. The notes are the keyboard's, or the project's MIDI "
            "file while no key is held. One note counts as a root with its major third and fifth; notes that make no clear "
            "chord keep the one before. The first call makes the block (the wheel of fifths unless `wheels` says "
            "otherwise). harmony/root, harmony/third and harmony/fifth are the colours now, and the signals chord.root, "
            "chord.minor, chord.confidence, chord.change and harmony.<color>.<r|g|b> can drive routes. What is not named stays. "
            "Try it with rehearsal.run and a few chords as `notes`: `harmony` in its answer lists each chord and its colours. One undo step.",
            schema::object(settingsProperties()), outputSchema(json::object()), edits(false), set);
    addTool(registry, "harmony.remove", "Remove the harmony colours",
            "Take the harmony out of the project. What it coloured goes back to its own colours. One undo step.",
            schema::object(json::object()), schema::object({{"removed", schema::boolean("There was one")}}, {"removed"}),
            edits(true), remove);
}

} // namespace avgen::api
