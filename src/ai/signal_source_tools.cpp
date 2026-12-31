#include "ai/signal_source_tools.hpp"

#include "ai/tool_context.hpp"
#include "app/engine.hpp"
#include "app/source_document.hpp"
#include "params/parameter_set.hpp"
#include "signals/signal_bus.hpp"
#include "signals/source.hpp"

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>

namespace avgen::ai {

using nlohmann::json;

namespace {

// The kinds an agent may make: the ones the control panel's Add source offers. (`control`, `beatgrid`, `publish`, `signal`
// and `interpret` belong to MIDI, the beat grid, effects and the interpreter, which make them themselves.)
constexpr std::array<std::string_view, 6> kKinds{"lfo", "noise", "random", "envelope", "timeline", "macro"};

bool isKind(std::string_view kind) { return std::find(kKinds.begin(), kKinds.end(), kind) != kKinds.end(); }

std::string kindList() {
    std::string out;
    for (const std::string_view k : kKinds) {
        out += out.empty() ? "" : ", ";
        out += k;
    }
    return out;
}

// What each setting is, by "kind/key" (the keys themselves are read from the source, below).
const std::map<std::string, std::string>& settingMeaning() {
    static const std::map<std::string, std::string> m{
        {"lfo/shape", "sine, triangle, saw, square or samplehold (a new level each cycle)"},
        {"noise/seed", "whole number 0 to 4294967295; the same seed always gives the same wander (default: from the name)"},
        {"random/trigger", "the signal that draws a new value (default audio.onset): an event, or a level as it rises past 0.5, such as "
                           "macro.<knob> or a square lfo with beatSync, which is every so many beats"},
        {"random/steps", "2 to 64: choose one of that many instead, never the last one again; the value is k / (steps - 1); 0 for any value"},
        {"random/start", "the choice it begins with, from 0"},
        {"random/fadeSeconds", "with steps: the seconds one choice takes to fade into the next, 0 to 600"},
        {"random/seed", "whole number 0 to 4294967295 (default: from the name)"},
        {"random/cycle", "0 to 64; above 1 it steps through that many even levels in turn instead of drawing at random"},
        {"envelope/trigger", "the event signal that fires it (default audio.onset)"},
        {"timeline/keys", "[{time (seconds), value, interp: step, linear or smooth}], replaced whole"},
        {"timeline/loopLength", "seconds, 0 or more; 0 does not loop"},
        {"timeline/mode", "value (the keys are a curve) or event (each key above 0 is a one-frame hit)"},
        {"macro/knobs", "[{name, default 0 to 1}], replaced whole; each knob is the parameter macros/<name> and the signal macro.<name>"},
    };
    return m;
}

const std::map<std::string, std::string>& parameterMeaning() {
    static const std::map<std::string, std::string> m{
        {"lfo/rate", "cycles per second"},
        {"lfo/phase", "where in the cycle it starts"},
        {"lfo/pulseWidth", "the share of a square wave that is high"},
        {"lfo/beatSync", "true: cycle on the music's beats, beatsPerCycle each; needs a tempo"},
        {"lfo/beatsPerCycle", "beats in one cycle when beatSync is on"},
        {"noise/rate", "how many new random points per second; higher is busier"},
        {"noise/smoothness", "0 jumps between points, 1 glides between them"},
        {"random/slewMs", "milliseconds to glide to each new value; 0 jumps"},
        {"envelope/attackMs", "milliseconds to rise to 1"},
        {"envelope/decayMs", "milliseconds to fall to the sustain level"},
        {"envelope/sustain", "the level held after the decay"},
        {"envelope/holdMs", "milliseconds held at the sustain level"},
        {"envelope/releaseMs", "milliseconds to fall to 0"},
        {"timeline/offset", "seconds the keys are shifted by"},
        {"timeline/scale", "speed of the keys' time"},
    };
    return m;
}

const std::map<std::string, std::string>& kindMeaning() {
    static const std::map<std::string, std::string> m{
        {"lfo", "lfo: a repeating wave of time. Signals lfo.<name> (0 to 1) and lfo.<name>.bipolar (-1 to 1). Breathing, "
                "pulsing, swaying."},
        {"noise", "noise: a smooth random wander, the same every play. Signal noise.<name> (0 to 1). Flicker, shimmer, "
                  "wobble, drift."},
        {"random", "random: a new random value each time its trigger fires, or with `steps` one of that many choices. Signal "
                   "random.<name> (0 to 1); with steps also random.<name>.0, .1 and on: how much each choice shows, for the "
                   "opacity of layers in that order."},
        {"envelope", "envelope: a hit-shaped rise and fall each time its trigger fires. Signal env.<name> (0 to 1)."},
        {"timeline", "timeline: a curve you key by time, or hits at times. Signal timeline.<name> (0 to 1)."},
        {"macro", "macro: named knobs that fan out through routes. Signals macro.<knob> (0 to 1)."},
    };
    return m;
}

struct ParamInfo {
    std::string leaf;
    bool isBool = false;
    float def = 0.0f;
    float lo = 0.0f;
    float hi = 0.0f;
};

// The parameters a source of `kind` registers, read from a source made and attached to a scratch bus (so the ranges
// come from the class and are never copied here).
std::vector<ParamInfo> parametersOf(const std::string& kind) {
    signals::SignalBus bus;
    params::ParameterSet set;
    auto source = signals::SourceRack::create(kind, "x");
    std::vector<ParamInfo> out;
    if (source == nullptr) {
        return out;
    }
    source->attach(bus, set);
    const std::string prefix = source->parameterPrefix();
    for (const params::IParameter* p : set.ordered()) {
        if (p->path().starts_with(prefix) && p->componentCount() == 1) {
            out.push_back({p->path().substr(prefix.size()), p->kind() == params::ParamKind::Bool, p->defaultComponent(0),
                           p->hardMin(0), p->hardMax(0)});
        }
    }
    return out;
}

// The settings keys a source of `kind` takes: the keys of its own settings JSON, plus the ones it only writes when set.
std::set<std::string> settingKeys(const std::string& kind) {
    std::set<std::string> keys;
    if (auto source = signals::SourceRack::create(kind, "x")) {
        for (const auto& [k, v] : source->settingsToJson().items()) {
            keys.insert(k);
        }
    }
    if (kind == "random") {
        keys.insert({"cycle", "steps", "start", "fadeSeconds"});
    }
    return keys;
}

std::string number(float v) {
    if (std::floor(v) == v && std::abs(v) < 1e7f) {
        return fmt::format("{}", static_cast<long long>(v));
    }
    return fmt::format("{:g}", v);
}

std::string describeKind(const std::string& kind) {
    std::string out = "\n- " + kindMeaning().at(kind);
    std::string settings;
    for (const std::string& key : settingKeys(kind)) {
        const auto meaning = settingMeaning().find(kind + "/" + key);
        settings += fmt::format("{}{}: {}", settings.empty() ? "" : "; ", key,
                                meaning == settingMeaning().end() ? std::string("see the kind") : meaning->second);
    }
    out += "\n  settings: " + (settings.empty() ? std::string("none") : settings) + ".";
    std::string parameters;
    for (const ParamInfo& p : parametersOf(kind)) {
        const auto meaning = parameterMeaning().find(kind + "/" + p.leaf);
        parameters += fmt::format("{}{} ({}): {}", parameters.empty() ? "" : "; ", p.leaf,
                                  p.isBool ? std::string("true or false, default ") + (p.def >= 0.5f ? "true" : "false")
                                           : fmt::format("{} to {}, default {}", number(p.lo), number(p.hi), number(p.def)),
                                  meaning == parameterMeaning().end() ? std::string() : meaning->second);
    }
    out += "\n  parameters: " + (parameters.empty() ? std::string("none (a knob's value is the parameter macros/<knob>)") : parameters) + ".";
    return out;
}

std::string kindsDescription() {
    std::string out;
    for (const std::string_view kind : kKinds) {
        out += describeKind(std::string(kind));
    }
    return out;
}

// ---- reads -----------------------------------------------------------------------------------------------------

bool containsNoCase(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) {
        return true;
    }
    const auto lower = [](unsigned char c) { return static_cast<char>(std::tolower(c)); };
    std::string h(haystack);
    std::string n(needle);
    std::transform(h.begin(), h.end(), h.begin(), lower);
    std::transform(n.begin(), n.end(), n.begin(), lower);
    return h.find(n) != std::string::npos;
}

json sourceEntry(app::Engine& engine, const signals::Source& source) {
    json parameters = json::object();
    const std::string prefix = source.parameterPrefix();
    for (const params::IParameter* p : engine.params().ordered()) {
        if (p != nullptr && p->componentCount() == 1 && p->path().starts_with(prefix)) {
            if (p->kind() == params::ParamKind::Bool) {
                parameters[p->path().substr(prefix.size())] = p->baseComponent(0) >= 0.5f;
            } else {
                parameters[p->path().substr(prefix.size())] = p->baseComponent(0);
            }
        }
    }
    return json{{"kind", source.kind()},
                {"name", source.name()},
                {"editable", isKind(source.kind())},
                {"outputs", source.outputs()},
                {"settings", source.settingsToJson()},
                {"parameters", std::move(parameters)}};
}

signals::Source* findByName(app::Engine& engine, const std::string& name) {
    for (const auto& source : engine.sources().sources()) {
        if (source->name() == name) {
            return source.get();
        }
    }
    return nullptr;
}

std::string sourceNames(app::Engine& engine) {
    std::string out;
    for (const auto& source : engine.sources().sources()) {
        if (isKind(source->kind())) {
            out += (out.empty() ? "" : ", ") + source->name();
        }
    }
    return out.empty() ? std::string("none yet") : out;
}

// ---- checks ----------------------------------------------------------------------------------------------------

ToolResult invalid(std::string message, std::string recovery, const char* field) {
    return ToolResult::failure(ToolErrorCode::InvalidArguments, std::move(message), std::move(recovery),
                               json{{"field", field}});
}

bool validName(const std::string& name) {
    if (name.empty() || name.size() > 40 || !(name[0] >= 'a' && name[0] <= 'z')) {
        return false;
    }
    return std::all_of(name.begin(), name.end(),
                       [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; });
}

std::uint32_t seedFromName(const std::string& name) {
    std::uint32_t h = 2166136261u; // FNV-1a: the same name gives the same seed on every machine and every run
    for (const char c : name) {
        h = (h ^ static_cast<std::uint8_t>(c)) * 16777619u;
    }
    return h;
}

std::optional<ToolResult> checkSettingKeys(const std::string& kind, const json& settings) {
    const std::set<std::string> allowed = settingKeys(kind);
    for (const auto& [key, value] : settings.items()) {
        if (!allowed.contains(key)) {
            std::string list;
            for (const std::string& k : allowed) {
                list += (list.empty() ? "" : ", ") + k;
            }
            return invalid(fmt::format("a {} source has no setting '{}'", kind, key),
                           allowed.empty() ? fmt::format("a {} source takes no settings", kind)
                                           : fmt::format("its settings are: {}", list),
                           "settings");
        }
    }
    return std::nullopt;
}

// A trigger must be a signal that exists, or the source would sit silent.
std::optional<ToolResult> checkTrigger(app::Engine& engine, const json& settings) {
    const auto it = settings.find("trigger");
    if (it == settings.end()) {
        return std::nullopt;
    }
    if (!it->is_string() || !engine.signals().find(it->get<std::string>())) {
        return ToolResult::failure(ToolErrorCode::NotFound,
                                   fmt::format("no signal named '{}' to trigger from", it->dump()),
                                   "call signal.list for the signals that exist; a trigger made by another source needs "
                                   "that source created first",
                                   json{{"field", "settings"}});
    }
    return std::nullopt;
}

// `values` against the parameters in `set` under `prefix`: each key must be one the source has, a number (or a true/false
// for an on/off one) inside its range. Nothing is clamped: a value out of range is refused.
std::optional<ToolResult> checkParameters(const params::ParameterSet& set, const std::string& prefix, const std::string& kind,
                                          const std::string& name, const json& values) {
    for (const auto& [leaf, value] : values.items()) {
        const params::IParameter* p = set.find(prefix + leaf);
        if (p == nullptr || p->componentCount() != 1 || !p->path().starts_with(prefix)) {
            std::string list;
            for (const params::IParameter* q : set.ordered()) {
                if (q->path().starts_with(prefix) && q->componentCount() == 1) {
                    list += (list.empty() ? "" : ", ") + q->path().substr(prefix.size());
                }
            }
            return invalid(fmt::format("the {} source '{}' has no parameter '{}'", kind, name, leaf),
                           list.empty() ? fmt::format("a {} source has no parameters of its own", kind)
                                        : fmt::format("its parameters are: {}", list),
                           "parameters");
        }
        const bool isBool = p->kind() == params::ParamKind::Bool;
        if (isBool ? !(value.is_boolean() || value.is_number()) : !value.is_number()) {
            return invalid(fmt::format("'{}' must be {}", leaf, isBool ? "true or false" : "a number"),
                           "give the value as a plain number", "parameters");
        }
        const float v = value.is_boolean() ? (value.get<bool>() ? 1.0f : 0.0f) : value.get<float>();
        if (!(v >= p->hardMin(0) && v <= p->hardMax(0))) {
            return ToolResult::failure(ToolErrorCode::OutOfRange,
                                       fmt::format("{} is outside '{}' range {} to {}", number(v), leaf,
                                                   number(p->hardMin(0)), number(p->hardMax(0))),
                                       "give a value inside the range", json{{"field", "parameters"}});
        }
    }
    return std::nullopt;
}

void applyParameters(app::Engine& engine, const std::string& prefix, const json& values) {
    for (const auto& [leaf, value] : values.items()) {
        if (params::IParameter* p = engine.params().find(prefix + leaf)) {
            p->setBaseComponent(0, value.is_boolean() ? (value.get<bool>() ? 1.0f : 0.0f) : value.get<float>());
        }
    }
}

json objectArg(const json& args, const char* key) {
    const auto it = args.find(key);
    return it != args.end() && it->is_object() ? *it : json::object();
}

// ---- tools -----------------------------------------------------------------------------------------------------

ToolAnnotations editAnnotations(bool destructive) {
    ToolAnnotations a;
    a.mutatesProject = true;
    a.undoable = true; // the source rack is in the snapshot and in the edit history's record (app/source_document.hpp)
    a.requiresMainThread = true;
    a.destructive = destructive;
    a.idempotent = false;
    a.executionClass = ExecutionClass::Rebind;
    return withLive(a, LiveShow::Paused, kLiveWhySnapshot);
}

json sourceOutputSchema() {
    return schema::object({{"kind", schema::string("The source's kind")},
                           {"name", schema::string("Its name")},
                           {"editable", schema::boolean("signal.set_source and signal.remove_source work on it")},
                           {"outputs", schema::array(schema::string("Signal name"),
                                                     "The signals it publishes: the `source` of a modulation.create")},
                           {"settings", schema::object(json::object(), {}, true)},
                           {"parameters", schema::object(json::object(), {}, true)}},
                          {"kind", "name", "outputs", "settings", "parameters"});
}

void add(ToolRegistry& r, std::string name, std::string title, std::string description, json input,
         ToolAnnotations annotations, json output, ToolFn fn) {
    Tool tool;
    tool.definition.name = std::move(name);
    tool.definition.title = std::move(title);
    tool.definition.description = std::move(description);
    tool.definition.inputSchema = std::move(input);
    tool.definition.outputSchema = std::move(output);
    tool.definition.annotations = std::move(annotations);
    tool.definition.since = 4;
    tool.execute = std::move(fn);
    r.add(std::move(tool));
}

ToolResult createSource(const json& args, ToolContext& ctx) {
    app::Engine& engine = ctx.engine();
    const std::string kind = args.at("kind").get<std::string>();
    const std::string name = args.at("name").get<std::string>();
    if (!isKind(kind)) {
        return invalid(fmt::format("'{}' is not a kind of source", kind), "the kinds are: " + kindList(), "kind");
    }
    if (!validName(name)) {
        return invalid(fmt::format("'{}' is not a usable name", name),
                       "use lower-case letters, digits and _, starting with a letter, up to 40 characters", "name");
    }
    if (const signals::Source* existing = findByName(engine, name)) {
        return ToolResult::failure(ToolErrorCode::Conflict,
                                   fmt::format("a {} source called '{}' already exists", existing->kind(), name),
                                   "choose another name, or change it with signal.set_source", json{{"field", "name"}});
    }
    json settings = objectArg(args, "settings");
    const json parameters = objectArg(args, "parameters");
    if (auto bad = checkSettingKeys(kind, settings)) {
        return *bad;
    }
    if (auto bad = checkTrigger(engine, settings)) {
        return *bad;
    }
    // A noise or random source is seeded from its name unless told otherwise, so two of them wander differently and
    // the same project gives the same wander every time.
    if ((kind == "noise" || kind == "random") && !settings.contains("seed")) {
        settings["seed"] = seedFromName(name);
    }
    auto made = signals::SourceRack::create(kind, name);
    if (auto r = made->settingsFromJson(settings); !r) {
        return invalid(r.error().message, "see the settings in this tool's description", "settings");
    }
    if (kind == "macro") {
        for (const std::string& output : made->outputs()) {
            if (engine.params().find("macros/" + output.substr(6)) != nullptr) {
                return ToolResult::failure(ToolErrorCode::Conflict,
                                           fmt::format("a knob called '{}' already exists", output.substr(6)),
                                           "name the knob something else", json{{"field", "settings"}});
            }
        }
    }
    // The parameters are checked against this source's own, attached to a scratch set, before the project is touched.
    signals::SignalBus scratchBus;
    params::ParameterSet scratch;
    auto probe = signals::SourceRack::create(kind, name);
    probe->attach(scratchBus, scratch);
    if (auto bad = checkParameters(scratch, made->parameterPrefix(), kind, name, parameters)) {
        return *bad;
    }

    engine.sources().add(std::move(made));
    engine.rebind();
    const signals::Source* source = engine.sources().find(kind, name);
    applyParameters(engine, source->parameterPrefix(), parameters);
    json out = sourceEntry(engine, *source);
    ctx.changes().note("sources/" + name, fmt::format("a {} source, signal {}", kind, out.at("outputs").empty()
                                                                                         ? std::string("(none)")
                                                                                         : out.at("outputs").at(0).get<std::string>()));
    return ToolResult::ok(std::move(out), fmt::format("Added the {} source '{}'", kind, name));
}

ToolResult setSource(const json& args, ToolContext& ctx) {
    app::Engine& engine = ctx.engine();
    const std::string name = args.at("name").get<std::string>();
    signals::Source* source = findByName(engine, name);
    if (source == nullptr) {
        return ToolResult::failure(ToolErrorCode::NotFound, fmt::format("no source is called '{}'", name),
                                   "the sources are: " + sourceNames(engine) + " (signal.list shows them)",
                                   json{{"field", "name"}});
    }
    const std::string kind = source->kind();
    if (!isKind(kind)) {
        return ToolResult::failure(ToolErrorCode::Unsupported,
                                   fmt::format("'{}' is a {} source that the engine itself keeps", name, kind),
                                   "only lfo, noise, random, envelope, timeline and macro sources can be changed here");
    }
    const json settings = objectArg(args, "settings");
    const json parameters = objectArg(args, "parameters");
    if (settings.empty() && parameters.empty()) {
        return invalid("nothing to change", "give settings, parameters, or both", "settings");
    }
    if (auto bad = checkSettingKeys(kind, settings)) {
        return *bad;
    }
    if (auto bad = checkTrigger(engine, settings)) {
        return *bad;
    }
    if (auto bad = checkParameters(engine.params(), source->parameterPrefix(), kind, name, parameters)) {
        return *bad;
    }
    // Settings are read whole or not at all by each kind, so a refused value leaves the source as it was.
    if (!settings.empty()) {
        std::map<std::string, float> kept; // a macro's knobs the new list keeps hold their values
        if (kind == "macro" && settings.contains("knobs")) {
            auto probe = signals::SourceRack::create(kind, name);
            if (auto r = probe->settingsFromJson(settings); !r) {
                return invalid(r.error().message, "see the settings in this tool's description", "settings");
            }
            for (const std::string& output : probe->outputs()) {
                const std::string knob = output.substr(6);
                const params::IParameter* existing = engine.params().find("macros/" + knob);
                const bool mine = existing != nullptr && std::find(source->outputs().begin(), source->outputs().end(), output) !=
                                                             source->outputs().end();
                if (existing != nullptr && !mine) {
                    return ToolResult::failure(ToolErrorCode::Conflict,
                                               fmt::format("a knob called '{}' already exists", knob),
                                               "name the knob something else", json{{"field", "settings"}});
                }
            }
            for (const std::string& output : source->outputs()) {
                kept["macros/" + output.substr(6)] = engine.params().find("macros/" + output.substr(6))->baseComponent(0);
            }
            engine.sources().remove(kind, name); // takes the old knobs' parameters out
            auto fresh = signals::SourceRack::create(kind, name);
            (void)fresh->settingsFromJson(settings);
            engine.sources().add(std::move(fresh));
            for (const auto& [path, value] : kept) {
                if (params::IParameter* p = engine.params().find(path)) {
                    p->setBaseComponent(0, value);
                }
            }
            source = engine.sources().find(kind, name);
        } else if (auto r = source->settingsFromJson(settings); !r) {
            return invalid(r.error().message, "see the settings in this tool's description", "settings");
        }
        engine.sources().attach(engine.signals(), engine.params()); // a timeline's mode names its output an event or not
    }
    applyParameters(engine, source->parameterPrefix(), parameters);
    engine.rebind();
    json out = sourceEntry(engine, *source);
    ctx.changes().note("sources/" + name, "changed");
    return ToolResult::ok(std::move(out), fmt::format("Changed the {} source '{}'", kind, name));
}

ToolResult removeSource(const json& args, ToolContext& ctx) {
    app::Engine& engine = ctx.engine();
    const std::string name = args.at("name").get<std::string>();
    const bool removeRoutes = args.value("removeRoutes", false);
    signals::Source* source = findByName(engine, name);
    if (source == nullptr) {
        return ToolResult::failure(ToolErrorCode::NotFound, fmt::format("no source is called '{}'", name),
                                   "the sources are: " + sourceNames(engine) + " (signal.list shows them)",
                                   json{{"field", "name"}});
    }
    const std::string kind = source->kind();
    if (!isKind(kind)) {
        return ToolResult::failure(ToolErrorCode::Unsupported,
                                   fmt::format("'{}' is a {} source that the engine itself keeps", name, kind),
                                   "only lfo, noise, random, envelope, timeline and macro sources can be removed here");
    }
    const std::vector<std::string> outputs = source->outputs();
    const std::string prefix = source->parameterPrefix();
    const auto isOutput = [&](const std::string& s) { return std::find(outputs.begin(), outputs.end(), s) != outputs.end(); };

    // Another source triggered by this one would go silent, and a route cannot stand in for it: say which, and stop.
    std::vector<std::string> dependants;
    for (const auto& other : engine.sources().sources()) {
        if (other.get() == source) {
            continue;
        }
        const json settings = other->settingsToJson();
        if (settings.contains("trigger") && settings.at("trigger").is_string() && isOutput(settings.at("trigger").get<std::string>())) {
            dependants.push_back(fmt::format("the {} source '{}'", other->kind(), other->name()));
        }
    }
    if (!dependants.empty()) {
        return ToolResult::failure(ToolErrorCode::Conflict,
                                   fmt::format("'{}' triggers {}", name, fmt::join(dependants, ", ")),
                                   "remove or change those sources first", json{{"dependants", dependants}});
    }

    // Routes that read it, use it for depth, or write to its parameters.
    auto& routes = engine.modulator().routes();
    std::vector<std::size_t> using_;
    for (std::size_t i = 0; i < routes.size(); ++i) {
        const params::ModRoute& r = routes[i];
        if (isOutput(r.source) || (!r.depthSource.empty() && isOutput(r.depthSource)) || r.target.starts_with(prefix)) {
            using_.push_back(i);
        }
    }
    json named = json::array();
    std::vector<std::string> lines;
    for (const std::size_t i : using_) {
        named.push_back(json{{"index", i}, {"source", routes[i].source}, {"target", routes[i].target}});
        lines.push_back(fmt::format("route {} ({} -> {})", i, routes[i].source, routes[i].target));
    }
    if (!using_.empty() && !removeRoutes) {
        return ToolResult::failure(ToolErrorCode::Conflict,
                                   fmt::format("'{}' is used by {}", name, fmt::join(lines, ", ")),
                                   "remove those routes with modulation.remove, or pass removeRoutes: true to remove them "
                                   "together with the source",
                                   json{{"routes", named}});
    }
    for (const std::size_t i : using_) {
        if (routes[i].fromGraph || routes[i].fromEntity) {
            return ToolResult::failure(ToolErrorCode::Conflict,
                                       fmt::format("route {} ({} -> {}) is owned by a {} and would be recreated", i,
                                                   routes[i].source, routes[i].target,
                                                   routes[i].fromGraph ? "procedural graph" : "entity reaction"),
                                       "change the graph or the entity's reactions instead", json{{"routes", named}});
        }
    }
    for (auto it = using_.rbegin(); it != using_.rend(); ++it) {
        routes.erase(routes.begin() + static_cast<std::ptrdiff_t>(*it));
    }
    engine.sources().remove(kind, name);
    engine.rebind();
    json out;
    out["removed"] = json{{"kind", kind}, {"name", name}};
    out["removedRoutes"] = named;
    out["remaining"] = engine.sources().sources().size();
    ctx.changes().note("sources/" + name, using_.empty() ? std::string("removed")
                                                        : fmt::format("removed with {} route(s)", using_.size()));
    return ToolResult::ok(std::move(out), using_.empty() ? fmt::format("Removed the {} source '{}'", kind, name)
                                                         : fmt::format("Removed the {} source '{}' and {} route(s)", kind,
                                                                       name, using_.size()));
}

} // namespace

json signalSourcesJson(app::Engine& engine, std::string_view query) {
    json list = json::array();
    for (const auto& source : engine.sources().sources()) {
        bool match = containsNoCase(source->kind(), query) || containsNoCase(source->name(), query);
        for (const std::string& output : source->outputs()) {
            match = match || containsNoCase(output, query);
        }
        if (match) {
            list.push_back(sourceEntry(engine, *source));
        }
    }
    return list;
}

void registerSignalSourceTools(ToolRegistry& registry) {
    const json settingsArg = schema::object(json::object(), {}, true);
    add(registry, "signal.create_source", "Add a signal source",
        "Make a signal source: a value that moves by itself, which a modulation route can then drive any parameter "
        "from. Use it for a flicker, a pulse, a wobble or a breath, instead of keying the parameter by hand: create the "
        "source, then modulation.create from its signal (named in `outputs`) to the parameter. Its name is lower-case "
        "letters, digits and _, and no two sources share a name. A noise or random source is seeded (from its name unless "
        "you give `seed`), so it plays the same every time, and a noise, lfo or timeline source lands where a play would "
        "after a seek; a random or envelope source depends on the events before it, so a seek starts it over. Settings "
        "and parameters not named keep their defaults; a name this kind does not have, or a value outside its range, "
        "is refused. The kinds:" + kindsDescription(),
        schema::object({{"kind", schema::string("What kind of source", std::vector<std::string>(kKinds.begin(), kKinds.end()))},
                        {"name", schema::string("Its name, e.g. 'flicker'; the signal is <kind prefix>.<name>")},
                        {"settings", settingsArg},
                        {"parameters", settingsArg}},
                       {"kind", "name"}),
        editAnnotations(false), sourceOutputSchema(), createSource);

    add(registry, "signal.set_source", "Change a signal source",
        "Change an existing source's settings and parameters; whatever is not named stays as it was. The names and "
        "ranges are those of signal.create_source. A change that is refused leaves the source as it was.",
        schema::object({{"name", schema::string("The source's name (signal.list shows them)")},
                        {"settings", settingsArg},
                        {"parameters", settingsArg}},
                       {"name"}),
        editAnnotations(false), sourceOutputSchema(), setSource);

    add(registry, "signal.remove_source", "Remove a signal source",
        "Delete a source. A route that reads it, takes its depth from it or writes to its parameters would be left "
        "doing nothing, so the call is refused and names those routes; pass removeRoutes: true to remove them together "
        "with the source, in the same undo step. A source that triggers another source is refused too, and the other must "
        "go first. Routes a procedural graph or an entity owns are never removed.",
        schema::object({{"name", schema::string("The source's name")},
                        {"removeRoutes", schema::boolean("Also remove the routes that use it")}},
                       {"name"}),
        editAnnotations(true),
        schema::object({{"removed", schema::object(json::object(), {}, true)},
                        {"removedRoutes", schema::array(schema::object(json::object(), {}, true), "The routes removed with it")},
                        {"remaining", schema::integer("Sources left")}},
                       {"removed", "removedRoutes", "remaining"}),
        removeSource);
}

} // namespace avgen::ai
