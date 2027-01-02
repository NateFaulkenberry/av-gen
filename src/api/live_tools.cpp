// The live-scene tools (ADR-3320): the open project's live mode, its MIDI mappings and its named control channels.
//
//   project.set_live_mode   `sonic.live`, on or off. Turning it on switches live input on as signals only: no capture
//                           device is opened, no MIDI input chosen and no transport started (the person does those).
//   midi.list_mappings      every mapping of the project and the scene, with who made it and whether it applies.
//   midi.recent_controls    what the person moved lately (the live monitor), in midi.add_mapping's words.
//   midi.add_mapping        a CC, note, note range, pitch bend or pressure to a parameter, a macro knob or a control
//   midi.set_mapping        channel.
//   midi.remove_mapping
//   midi.add_key_mappings   one mapping for each note of a range, each to its own target
//   midi.set_channel        a named control channel, `control.<name>`, and the value it rests at.
//   midi.remove_channel
//
// Every edit goes through the "sonic" and "midiMappings" project blocks, which the transaction snapshot and Studio's
// edit history restore, and which hold nothing about devices, OSC, app actions or the controller rig. A mapping the
// person made is never replaced, switched off or removed unless the call names it.

#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "api/session.hpp"
#include "api/version.hpp"
#include "app/control_hub.hpp"
#include "app/engine.hpp"
#include "audio/audio_input.hpp"
#include "control/control_map.hpp"
#include "control/midi_learn.hpp"
#include "params/parameter.hpp"

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <optional>
#include <string>
#include <vector>

namespace avgen::api {

using nlohmann::json;
namespace schema = ai::schema;
using ai::ToolErrorCode;
using ai::ToolResult;

namespace {

ToolResult refuse(ToolErrorCode code, std::string message, std::string recovery, json details = nullptr) {
    return ToolResult::failure(code, std::move(message), std::move(recovery), std::move(details));
}

ai::ToolAnnotations editAnnotations(bool destructive) {
    ai::ToolAnnotations a;
    a.mutatesProject = true;
    a.undoable = true;
    a.destructive = destructive;
    a.requiresMainThread = true;
    a.executionClass = ai::ExecutionClass::Rebind;
    return ai::withLive(a, ai::LiveShow::Never, "it changes what the audience's hardware and music drive");
}

ai::ToolAnnotations readAnnotations() {
    ai::ToolAnnotations a;
    a.readOnly = true;
    a.idempotent = true;
    a.requiresMainThread = true;
    return ai::withLive(a, ai::LiveShow::Safe);
}

// ---- what a mapping may say ------------------------------------------------------------------------------------------

const std::vector<std::string> kKinds{"cc", "note", "noteEvent", "pitchBend", "pressure", "polyPressure"};

// The keys a mapping takes, and the record's own name for each.
struct Field {
    const char* argument;
    const char* record;
};
constexpr Field kFields[] = {{"kind", "kind"},       {"number", "number"},   {"numberHigh", "numberHigh"},
                             {"parameter", "parameter"}, {"component", "component"}, {"control", "signal"},
                             {"min", "min"},         {"max", "max"},         {"curve", "curve"},
                             {"invert", "invert"},   {"toggle", "toggle"},   {"velocity", "velocity"},
                             {"pickup", "pickup"},   {"smoothMs", "smoothMs"}, {"sensitivity", "scale"},
                             {"offset", "offset"},   {"encoder", "encoder"}, {"enabled", "enabled"}};

json mappingProperties() {
    return json{
        {"kind", schema::string("What moves it: a controller, a note held (a gate), a note hit (a pulse), the pitch "
                                "wheel or pressure. A new mapping defaults to cc",
                                kKinds)},
        {"number", schema::integer("The controller or note number (60 is middle C). Required for cc; omit for any note",
                                   0, 127)},
        {"numberHigh", schema::integer("Notes and poly pressure: the top of a range that starts at `number`", 0, 127)},
        {"midiChannel", schema::integer("The MIDI channel, 1 to 16; omit for any", 1, 16)},
        {"parameter", schema::string("The parameter it sets (parameter.search); a macro knob is macros/<name>. Give "
                                     "this or `control`")},
        {"component", schema::integer("One component of a vector parameter; omit for all", 0, 15)},
        {"control", schema::string("The control channel it drives, without 'control.'; routes read control.<name>. "
                                   "Give this or `parameter`")},
        {"min", schema::number("The value at the bottom of the control's travel (default: the parameter's soft minimum, "
                               "0 for a channel)")},
        {"max", schema::number("The value at the top (default: the parameter's soft maximum, 1 for a channel)")},
        {"curve", schema::string("How the travel maps", {"linear", "exponential", "logarithmic", "s-curve"})},
        {"invert", schema::boolean("Run the travel backwards")},
        {"toggle", schema::boolean("A note flips between min and max instead of holding")},
        {"velocity", schema::boolean("A note's level follows how hard it is played (default true)")},
        {"pickup", schema::boolean("Ignore the knob until it reaches the value it controls, so nothing jumps")},
        {"smoothMs", schema::number("Glide time in milliseconds", 0.0, 10000.0)},
        {"sensitivity", schema::number("Multiplies the travel (a relative encoder: the step size)", -16.0, 16.0)},
        {"offset", schema::number("Added to the travel, before the range", -1.0, 1.0)},
        {"encoder", schema::string("How an endless knob sends its turns",
                                   {"absolute", "relative-2c", "relative-offset", "relative-sign"})},
        {"enabled", schema::boolean("Whether it applies")},
        {"scope", schema::string("project (the default) or scene (only while this scene is open)")},
        {"replaces", schema::array(schema::string("A mapping id"),
                                   "Ids of the person's mappings this one may take over from. Only when they asked")}};
}

// The arguments this tool does not take, said in the words that explain why.
std::optional<ToolResult> refusedArguments(const json& args, const std::vector<std::string>& known) {
    for (const auto& [key, value] : args.items()) {
        if (std::find(known.begin(), known.end(), key) != known.end()) {
            continue;
        }
        if (key == "device" || key == "deviceName" || key == "source") {
            return refuse(ToolErrorCode::PermissionDenied,
                          fmt::format("'{}' is not set from here: which MIDI devices are used is the person's and this "
                                      "machine's choice, and a mapping made here listens to every device",
                                      key),
                          "leave it out; the person can tie a mapping to one device in the MIDI panel",
                          json{{"field", key}});
        }
        if (key == "action") {
            return refuse(ToolErrorCode::PermissionDenied,
                          "a mapping made here cannot fire an app action (play, next scene and the like): those are the "
                          "person's to map",
                          "map a parameter or a control channel; the person can map actions in the MIDI panel",
                          json{{"field", key}});
        }
        return refuse(ToolErrorCode::InvalidArguments,
                      fmt::format("'{}' is not something this tool sets. OSC settings, MIDI devices and the controller "
                                  "rig are the person's",
                                  key),
                      fmt::format("the arguments are: {}", fmt::join(known, ", ")), json{{"field", key}});
    }
    return std::nullopt;
}

std::vector<std::string> mappingArgumentNames(bool withId) {
    std::vector<std::string> out;
    for (const auto& [key, value] : mappingProperties().items()) {
        out.push_back(key);
    }
    if (withId) {
        out.emplace_back("id");
    }
    return out;
}

const char* madeBy(const control::MidiBinding& b) {
    switch (b.scope) {
    case control::MidiScope::Default: return "scene";
    case control::MidiScope::Rig: return "rig";
    default: return control::midiMadeByAssistant(b) ? "assistant" : "person";
    }
}

// Whose a mapping is, for the refusals: everything the person made, in the project or in their controller rig.
bool persons(const control::MidiBinding& b) {
    return b.scope == control::MidiScope::Rig ||
           ((b.scope == control::MidiScope::Project || b.scope == control::MidiScope::Scene) &&
            !control::midiMadeByAssistant(b));
}

std::string targetText(const control::BindingTarget& t) {
    if (t.action != control::MidiAction::None) {
        return control::midiActionLabel(t.action);
    }
    std::string out;
    if (!t.parameter.empty()) {
        out = t.parameter;
        if (t.component >= 0) {
            out += fmt::format("[{}]", t.component);
        }
    }
    if (!t.signal.empty()) {
        out += (out.empty() ? "" : " and ") + ("control." + t.signal);
    }
    return out;
}

std::string named(const control::MidiBinding& b) {
    return fmt::format("{} ({} -> {})", b.id, control::midiSourceLabel(b), targetText(b.target));
}

json mappingJson(const control::MidiBinding& b, control::MidiMappingState state, const std::string& by) {
    json j = b.invalid() ? json{{"id", b.id}, {"problem", b.invalidReason}} : control::midiBindingToJson(b);
    j.erase("assistant");
    j.erase("source");
    j.erase("channel");
    if (!b.invalid()) {
        if (b.channel >= 0) {
            j["midiChannel"] = b.channel + 1;
        }
        if (const auto it = j.find("signal"); it != j.end()) {
            j["control"] = *it;
            j.erase("signal");
        }
        if (const auto it = j.find("scale"); it != j.end()) {
            j["sensitivity"] = *it;
            j.erase("scale");
        }
        j["id"] = b.id;
        j["from"] = control::midiSourceLabel(b);
        j["to"] = targetText(b.target);
        j["scope"] = control::midiScopeName(b.scope);
    }
    j["madeBy"] = madeBy(b);
    j["state"] = control::midiMappingStateName(state);
    if (!by.empty()) {
        j["by"] = by;
    }
    return j;
}

json mappingOf(const app::Engine& engine, const control::ControlMap& map, const std::string& id) {
    for (const auto& r : control::resolveMidiMappings(map, engine.midiSceneKey())) {
        if (r.binding->id == id) {
            return mappingJson(*r.binding, r.state, r.by);
        }
    }
    return json();
}

// The person's mappings that apply in `before` and would not in `after`.
std::vector<const control::MidiBinding*> takenOver(const control::ControlMap& before, const control::ControlMap& after,
                                                   const std::string& scene, const std::string& except) {
    std::vector<const control::MidiBinding*> out;
    const auto now = control::resolveMidiMappings(after, scene);
    for (const auto& was : control::resolveMidiMappings(before, scene)) {
        if (was.state != control::MidiMappingState::Active || !persons(*was.binding) || was.binding->id == except) {
            continue;
        }
        const bool applies = std::any_of(now.begin(), now.end(), [&](const control::ResolvedMapping& r) {
            return r.binding->id == was.binding->id && r.state == control::MidiMappingState::Active;
        });
        if (!applies) {
            out.push_back(was.binding);
        }
    }
    return out;
}

// ---- what the person is touching -------------------------------------------------------------------------------------

constexpr double kRecentSeconds = 30.0;

json recentJson(const app::Engine& engine, const control::MidiRecentControl& c, double now) {
    const app::ControlHub& hub = engine.control();
    const control::MidiMessage& m = c.message;
    const std::vector<control::MidiDeviceSlot>& devices = hub.midiDevices();
    using K = control::MidiKind;
    json j{{"midiChannel", m.channel + 1},
           {"device", m.device < devices.size() ? devices[m.device].name : std::string()},
           {"secondsAgo", std::round(std::max(0.0, now - c.seconds) * 10.0) / 10.0},
           {"value", c.value},
           {"lowest", c.low},
           {"highest", c.high}};
    bool mappable = true;
    switch (m.kind) {
    case K::ControlChange: j["kind"] = "cc"; j["number"] = m.data1; break;
    case K::NoteOn: j["kind"] = "note"; j["number"] = m.data1; j["held"] = c.held; break;
    case K::PolyPressure: j["kind"] = "polyPressure"; j["number"] = m.data1; break;
    case K::PitchBend: j["kind"] = "pitchBend"; break;
    case K::ChannelPressure: j["kind"] = "pressure"; break;
    default:
        j["kind"] = m.kind == K::Rpn ? "rpn" : "nrpn";
        j["number"] = m.param;
        mappable = false;
        break;
    }
    j["mappable"] = mappable;
    if (m.kind == K::ControlChange) {
        j["endless"] = c.endless;
        if (!c.encoder.empty()) {
            j["encoder"] = c.encoder;
        }
    }
    if (m.device < devices.size() && !devices[m.device].connected) {
        j["disconnected"] = true;
    }
    if (c.switchedOff) {
        j["switchedOff"] = true;
    }
    json mapped = json::array();
    const control::MidiBinding source = control::midiBindingFromMessage(m, devices, false, false, false);
    for (const control::MidiBinding* b : control::midiCollisions(hub.activeMap(), engine.midiSceneKey(), source)) {
        mapped.push_back(json{{"id", b->id}, {"target", targetText(b->target)}, {"madeBy", madeBy(*b)}});
    }
    j["mappedTo"] = std::move(mapped);
    return j;
}

ToolResult recentControls(const json& args, ai::ToolContext& ctx) {
    app::Engine& engine = ctx.engine();
    const app::ControlHub& hub = engine.control();
    const double within = args.value("withinSeconds", kRecentSeconds);
    const double now = hub.clockSeconds();
    json controls = json::array();
    json keys = json::array();
    for (const control::MidiRecentControl& c : control::midiRecentControls(hub.monitor(), now, within)) {
        const control::MidiKind k = c.message.kind;
        const bool key = k == control::MidiKind::NoteOn || k == control::MidiKind::PolyPressure ||
                         k == control::MidiKind::ChannelPressure;
        (key ? keys : controls).push_back(recentJson(engine, c, now));
    }
    json devices = json::array();
    bool connected = false;
    for (const control::MidiDeviceSlot& d : hub.midiDevices()) {
        if (d.connected) {
            connected = true;
            if (hub.deviceEnabled(static_cast<std::uint16_t>(&d - hub.midiDevices().data()))) {
                devices.push_back(d.name);
            }
        }
    }
    const bool listening = !devices.empty();
    std::string note;
    if (engine.takeRun() != nullptr) {
        note = "A recorded take is playing: what is moved now is not heard. Stop it first.";
    } else if (!listening && connected) {
        note = "Every connected MIDI device is switched off on this machine (MIDI panel).";
    } else if (!listening && hub.status().midiOpen) {
        note = "No MIDI device is connected.";
    } else if (!listening) {
        note = "No MIDI device is being listened to in this session: nothing that is moved is heard. The person "
               "connects one and switches MIDI on in the MIDI panel.";
    } else if (controls.empty() && keys.empty()) {
        note = fmt::format("Nothing was moved in the last {} seconds.", within);
    }
    const std::string summary = fmt::format("{} control(s) and {} key(s) moved lately", controls.size(), keys.size());
    json out{{"controls", std::move(controls)},
             {"keys", std::move(keys)},
             {"listening", listening},
             {"devices", std::move(devices)},
             {"withinSeconds", within},
             {"note", note}};
    return ToolResult::ok(std::move(out), note.empty() ? summary : note);
}

// The control map with `map`'s mappings and channels, installed through the one block writer.
std::optional<ToolResult> install(app::Engine& engine, const control::ControlMap& map) {
    if (auto r = engine.applyProjectBlocks({{"midiMappings", control::midiMappingsBlock(map)}}); !r) {
        return refuse(ToolErrorCode::InvalidArguments, r.error().message, "nothing was changed");
    }
    return std::nullopt;
}

// One mapping checked and put into `map`, which the caller installs or throws away.
struct Staged {
    control::MidiBinding binding;
    bool persons = false; // it changes a mapping the person made
};

std::optional<ToolResult> stage(const json& args, ai::ToolContext& ctx, bool adding, control::ControlMap& map,
                                Staged& staged) {
    app::Engine& engine = ctx.engine();
    const std::string scope = args.value("scope", std::string{});
    if (scope == "rig") {
        return refuse(ToolErrorCode::PermissionDenied,
                      "the controller rig is the person's setup for every project, kept on this machine; it is not "
                      "written from here",
                      "use scope project or scene", json{{"field", "scope"}});
    }
    if (!scope.empty() && scope != "project" && scope != "scene") {
        return refuse(ToolErrorCode::InvalidArguments, fmt::format("scope '{}' is not project or scene", scope),
                      "use project or scene", json{{"field", "scope"}});
    }

    const std::string sceneKey = engine.midiSceneKey();
    const std::string id = adding ? control::newMidiMappingId() : args.value("id", std::string{});
    const control::MidiBinding* existing = adding ? nullptr : map.findMidi(id);
    if (!adding) {
        if (existing == nullptr) {
            return refuse(ToolErrorCode::NotFound, fmt::format("no MIDI mapping '{}'", id),
                          "midi.list_mappings gives the ids", json{{"field", "id"}});
        }
        if (existing->scope == control::MidiScope::Rig) {
            return refuse(ToolErrorCode::PermissionDenied,
                          fmt::format("{} is in the person's controller rig, which is not written from here", named(*existing)),
                          "add a project mapping of your own, or ask the person to change it in the MIDI panel");
        }
        if (existing->scope == control::MidiScope::Default) {
            return refuse(ToolErrorCode::PermissionDenied,
                          fmt::format("{} is built into the scene", named(*existing)),
                          "add a project mapping of your own with midi.add_mapping");
        }
        if (existing->invalid()) {
            return refuse(ToolErrorCode::FailedPrecondition, fmt::format("mapping '{}' cannot be read", id),
                          "the person can remove it in the MIDI panel");
        }
        if (existing->target.action != control::MidiAction::None) {
            return refuse(ToolErrorCode::PermissionDenied,
                          fmt::format("{} fires an app action, which is the person's to map", named(*existing)),
                          "ask the person to change it in the MIDI panel");
        }
    }
    const bool wasAssistants = existing != nullptr && control::midiMadeByAssistant(*existing);

    // The record the project reader takes: what the mapping already says, with this call's arguments over it.
    json record = existing != nullptr ? control::midiBindingToJson(*existing)
                                      : json{{"id", id}, {"scope", "project"}, {"source", "*"}, {"channel", -1},
                                             {"kind", "cc"}, {"number", -1}};
    record.erase("assistant");
    if (args.contains("parameter") && args.contains("control")) {
        return refuse(ToolErrorCode::InvalidArguments, "give a parameter or a control channel, not both",
                      "two mappings can drive both");
    }
    if (args.contains("parameter")) {
        record.erase("signal");
        if (!args.contains("component")) {
            record.erase("component");
        }
        if (record.value("parameter", json()) != args.at("parameter")) {
            record.erase("min");
            record.erase("max");
        }
    }
    if (args.contains("control")) {
        for (const char* key : {"parameter", "component", "min", "max"}) {
            record.erase(key);
        }
    }
    if (args.contains("kind") && record.value("kind", json()) != args.at("kind")) {
        record.erase("number");
        record.erase("numberHigh");
    }
    for (const Field& f : kFields) {
        if (const auto it = args.find(f.argument); it != args.end()) {
            record[f.record] = *it;
        }
    }
    if (args.contains("midiChannel")) {
        record["channel"] = args.at("midiChannel").get<int>() - 1;
    }
    if (!scope.empty()) {
        record["scope"] = scope;
        record.erase("scene");
    }
    if (record.value("scope", std::string()) == "scene" && !record.contains("scene")) {
        record["scene"] = sceneKey;
    }

    const std::string kind = record.value("kind", std::string("cc"));
    if (std::find(kKinds.begin(), kKinds.end(), kind) == kKinds.end()) {
        return refuse(ToolErrorCode::InvalidArguments, fmt::format("a '{}' mapping is not made from here", kind),
                      fmt::format("kind is one of {}", fmt::join(kKinds, ", ")), json{{"field", "kind"}});
    }
    const bool noteKind = kind == "note" || kind == "noteEvent" || kind == "polyPressure";
    const bool numbered = record.value("number", -1) >= 0;
    if (kind == "cc" && !numbered) {
        return refuse(ToolErrorCode::InvalidArguments, "a cc mapping needs the controller number",
                      "give `number`, 0 to 127", json{{"field", "number"}});
    }
    if ((kind == "pitchBend" || kind == "pressure") && numbered) {
        return refuse(ToolErrorCode::InvalidArguments, fmt::format("{} has no number", kind), "leave `number` out",
                      json{{"field", "number"}});
    }
    if (record.contains("numberHigh") && (!noteKind || !numbered)) {
        return refuse(ToolErrorCode::InvalidArguments, "a range needs a note kind and its bottom note",
                      "give `number` and `numberHigh` with kind note, noteEvent or polyPressure",
                      json{{"field", "numberHigh"}});
    }

    const std::string parameter = record.value("parameter", std::string());
    const std::string channel = record.value("signal", std::string());
    if (parameter.empty() == channel.empty() && existing == nullptr) {
        return refuse(ToolErrorCode::InvalidArguments, "a mapping drives a parameter or a control channel",
                      "give `parameter` or `control`");
    }
    if (args.contains("parameter") || (adding && !parameter.empty())) {
        const params::IParameter* p = engine.params().find(parameter);
        if (p == nullptr) {
            return refuse(ToolErrorCode::NotFound, fmt::format("no parameter '{}'", parameter),
                          "find it with parameter.search; a macro knob is made with signal.create_source (kind macro, settings.knobs [{name}])",
                          json{{"field", "parameter"}});
        }
    }
    if (const params::IParameter* p = parameter.empty() ? nullptr : engine.params().find(parameter)) {
        const int component = record.value("component", -1);
        if (component >= static_cast<int>(p->componentCount())) {
            return refuse(ToolErrorCode::InvalidArguments,
                          fmt::format("'{}' has {} component(s)", parameter, p->componentCount()),
                          "leave `component` out for all of them", json{{"field", "component"}});
        }
        record["component"] = component;
        const std::size_t c = component < 0 ? 0 : static_cast<std::size_t>(component);
        if (!record.contains("min")) {
            record["min"] = p->softMin(c);
        }
        if (!record.contains("max")) {
            record["max"] = p->softMax(c);
        }
    }
    if (args.contains("control") && (channel.empty() || channel.starts_with("control.") ||
                                     channel.find_first_of(" /\\") != std::string::npos)) {
        return refuse(ToolErrorCode::InvalidArguments,
                      fmt::format("'{}' is not a channel name", channel),
                      "a short name without 'control.', spaces or slashes, e.g. 'intensity'", json{{"field", "control"}});
    }

    std::vector<std::string> warnings;
    auto binding = control::midiBindingFromJson(record, control::MidiScope::Project, &warnings);
    if (!binding) {
        return refuse(ToolErrorCode::InvalidArguments, binding.error().message, "nothing was changed");
    }
    // The assistant's own mappings carry its mark; one of the person's, changed because they asked, stays theirs.
    if (adding || wasAssistants) {
        binding->assistant = control::midiAssistantStamp(*binding);
    }

    if (adding) {
        map.midiUser.push_back(*binding);
    } else {
        *map.findMidi(id) = *binding;
    }
    staged = Staged{std::move(*binding), existing != nullptr && !wasAssistants};
    return std::nullopt;
}

// The `replaces` ids: the person's mappings this call was asked to take over from.
std::optional<ToolResult> readReplaces(const json& args, const control::ControlMap& map,
                                       std::vector<std::string>& allowed) {
    allowed = args.value("replaces", std::vector<std::string>{});
    for (const std::string& other : allowed) {
        if (map.findMidi(other) == nullptr) {
            return refuse(ToolErrorCode::NotFound, fmt::format("no MIDI mapping '{}' to replace", other),
                          "midi.list_mappings gives the ids", json{{"field", "replaces"}});
        }
    }
    return std::nullopt;
}

// Switches off the named mappings, refuses to take over any other of the person's, says which of theirs share a
// control with the new ones, and installs `map`. `ids` are the mappings this call made or changed.
std::optional<ToolResult> finish(ai::ToolContext& ctx, const control::ControlMap& before, control::ControlMap& map,
                                 const std::vector<std::string>& ids, const std::vector<std::string>& allowed,
                                 const std::string& except) {
    app::Engine& engine = ctx.engine();
    const std::string sceneKey = engine.midiSceneKey();
    const auto has = [](const std::vector<std::string>& list, const std::string& id) {
        return std::find(list.begin(), list.end(), id) != list.end();
    };
    // A named user mapping is switched off (never deleted); a rig mapping or a scene default gives way by precedence.
    for (auto& b : map.midiUser) {
        if (!has(ids, b.id) && has(allowed, b.id)) {
            b.enabled = false;
        }
    }
    std::vector<std::string> blocked;
    json blockedIds = json::array();
    for (const control::MidiBinding* b : takenOver(before, map, sceneKey, except)) {
        if (!has(allowed, b->id)) {
            blocked.push_back(named(*b));
            blockedIds.push_back(b->id);
        }
    }
    if (!blocked.empty()) {
        return refuse(ToolErrorCode::Conflict,
                      fmt::format("this would take over from the person's mapping(s): {}", fmt::join(blocked, "; ")),
                      "use another control or target. Only if the person asked for it, pass their ids in `replaces`",
                      json{{"mappings", blockedIds}});
    }
    std::vector<std::string> shared;
    for (const std::string& id : ids) {
        const control::MidiBinding* made = map.findMidi(id);
        for (const control::MidiBinding* other : control::midiCollisions(before, sceneKey, *made)) {
            if (other->id != id && persons(*other) && !has(shared, named(*other))) {
                shared.push_back(named(*other));
            }
        }
    }
    for (const std::string& other : shared) {
        ctx.warn("midi.shared_source", fmt::format("the same control already drives {}: both will move", other));
    }
    return install(engine, map);
}

ToolResult addOrSet(const json& args, ai::ToolContext& ctx, bool adding) {
    if (auto refused = refusedArguments(args, mappingArgumentNames(!adding))) {
        return std::move(*refused);
    }
    app::Engine& engine = ctx.engine();
    control::ControlMap map = engine.control().map();
    const control::ControlMap before = map;
    Staged staged;
    if (auto failed = stage(args, ctx, adding, map, staged)) {
        return std::move(*failed);
    }
    std::vector<std::string> allowed;
    if (auto failed = readReplaces(args, before, allowed)) {
        return std::move(*failed);
    }
    const std::string id = staged.binding.id;
    if (auto failed = finish(ctx, before, map, {id}, allowed, adding ? std::string() : id)) {
        return std::move(*failed);
    }
    if (staged.persons) {
        ctx.warn("midi.persons_mapping", fmt::format("{} is a mapping the person made; it was changed because this call "
                                                     "named it",
                                                     id));
    }
    ctx.changes().note("control/midi/" + id, adding ? "added" : "changed");
    json out{{"id", id}, {"mapping", mappingOf(engine, engine.control().map(), id)}};
    return ToolResult::ok(std::move(out), fmt::format("{} {}", adding ? "added" : "changed", named(staged.binding)));
}

// ---- one mapping for each key ----------------------------------------------------------------------------------------

constexpr std::string_view kNotePlace = "{note}";

json keyProperties() {
    const json all = mappingProperties();
    json out{{"from", schema::integer("The lowest note (21 is the bottom key of a piano)", 0, 127)},
             {"to", schema::integer("The highest note (108 is the top key of a piano)", 0, 127)},
             {"parameter", schema::string("The parameter each key sets, with {note} where the note number goes, e.g. "
                                          "macros/key_{note}. Each must exist. Give this or `control`")},
             {"control", schema::string("The control channel each key drives, with {note} where the number goes, e.g. "
                                        "key_{note}; the call declares them. Give this or `parameter`")},
             {"kind", schema::string("note: held while the key is down (the default). noteEvent: a pulse when it is hit",
                                     {"note", "noteEvent", "polyPressure"})}};
    for (const char* key : {"velocity", "min", "max", "curve", "invert", "toggle", "smoothMs", "midiChannel", "scope",
                            "replaces"}) {
        out[key] = all.at(key);
    }
    return out;
}

ToolResult addKeys(const json& args, ai::ToolContext& ctx) {
    std::vector<std::string> known;
    for (const auto& [key, value] : keyProperties().items()) {
        known.push_back(key);
    }
    if (auto refused = refusedArguments(args, known)) {
        return std::move(*refused);
    }
    const int from = args.value("from", -1);
    const int to = args.value("to", -1);
    if (from < 0 || to > 127 || to < from) {
        return refuse(ToolErrorCode::InvalidArguments, "`from` and `to` are note numbers, 0 to 127, `from` not above `to`",
                      "a piano's 88 keys are from 21 to 108", json{{"field", "from"}});
    }
    const bool toParameter = args.contains("parameter");
    if (toParameter == args.contains("control")) {
        return refuse(ToolErrorCode::InvalidArguments, "give `parameter` or `control`, one of the two",
                      "a name with {note} in it, e.g. macros/key_{note}");
    }
    const char* field = toParameter ? "parameter" : "control";
    const std::string pattern = args.value(field, std::string{});
    const std::size_t at = pattern.find(kNotePlace);
    if (at == std::string::npos) {
        return refuse(ToolErrorCode::InvalidArguments, fmt::format("'{}' has no {{note}} in it", pattern),
                      "each key has its own target: put {note} where the note number goes", json{{"field", field}});
    }

    app::Engine& engine = ctx.engine();
    control::ControlMap map = engine.control().map();
    const control::ControlMap before = map;
    std::vector<std::string> ids;
    json mappings = json::array();
    for (int note = from; note <= to; ++note) {
        json one = args;
        for (const char* key : {"from", "to", "replaces"}) {
            one.erase(key);
        }
        std::string name = pattern;
        name.replace(at, kNotePlace.size(), std::to_string(note));
        one[field] = name;
        one["number"] = note;
        if (!one.contains("kind")) {
            one["kind"] = "note";
        }
        Staged staged;
        if (auto failed = stage(one, ctx, true, map, staged)) {
            failed->error->message = fmt::format("note {}: {}. No mapping was added", note, failed->error->message);
            return std::move(*failed);
        }
        // ADR-3321: an event has nothing to rest at.
        if (!toParameter && staged.binding.kind != control::MidiBindKind::NoteEvent && map.restFor(name) == nullptr) {
            map.channelRests.push_back(control::ChannelRest{.name = name});
        }
        ids.push_back(staged.binding.id);
        mappings.push_back(json{{"note", note}, {"id", staged.binding.id}, {"to", targetText(staged.binding.target)}});
    }
    std::vector<std::string> allowed;
    if (auto failed = readReplaces(args, before, allowed)) {
        return std::move(*failed);
    }
    if (auto failed = finish(ctx, before, map, ids, allowed, std::string())) {
        return std::move(*failed);
    }
    ctx.changes().note("control/midi", fmt::format("{} key mappings added", ids.size()));
    json out{{"added", ids.size()}, {"mappings", std::move(mappings)}};
    return ToolResult::ok(std::move(out), fmt::format("added one mapping for each note {} to {}", from, to));
}

json channelJson(const control::ControlMap& map, const control::ChannelRest& c) {
    json users = json::array();
    for (const auto* list : {&map.midi, &map.midiRig, &map.midiUser}) {
        for (const auto& b : *list) {
            if (b.target.signal == c.name) {
                users.push_back(b.id);
            }
        }
    }
    return json{{"name", c.name}, {"signal", "control." + c.name}, {"rest", c.rest}, {"pickup", c.pickup},
                {"mappings", users}};
}

json openInput(const app::Engine& engine) {
    return engine.hasLiveInput() ? json(engine.audioInput()->deviceName()) : json(nullptr);
}

json mappingOutput() {
    return schema::object({{"id", schema::string("The mapping")},
                           {"mapping", schema::object(json::object(), {}, true)}},
                          {"id", "mapping"});
}

void addTool(ai::ToolRegistry& registry, const char* name, const char* title, std::string description, json input,
             json output, ai::ToolAnnotations annotations,
             std::function<ToolResult(const json&, ai::ToolContext&)> run) {
    ai::Tool tool;
    tool.definition.name = name;
    tool.definition.title = title;
    tool.definition.description = std::move(description);
    tool.definition.inputSchema = std::move(input);
    tool.definition.outputSchema = std::move(output);
    tool.definition.annotations = std::move(annotations);
    tool.definition.since = kApiLevel;
    tool.execute = std::move(run);
    registry.add(std::move(tool));
}

} // namespace

void registerLiveTools(ai::ToolRegistry& registry) {
    addTool(
        registry, "project.set_live_mode", "Make the project live",
        "Make the open project a live project (`live: true`) or an ordinary one again. A project with no song already "
        "follows live audio and MIDI (response.* and notes.* move from what is played), and the person chooses the audio "
        "input in Show setup. Making a project live also keeps its transport running without end, opens the person's "
        "saved inputs each time the project is opened, and, for a project with a song, preselects \"My live input\" "
        "when the person goes live. This never opens a microphone or an audio input, never changes which device is used "
        "and never starts playback or a show. One undo step; saved with the project.",
        schema::object({{"live", schema::boolean("Whether the project is made to be played live")}}, {"live"}),
        schema::object({{"live", schema::boolean("What the project is now")},
                        {"changed", schema::boolean("This call changed it")},
                        {"liveInputRunning", schema::boolean("Live signals are being computed in this session")},
                        {"audioInput", json{{"type", json::array({"string", "null"})},
                                            {"description", "The audio input that is open, if the person opened one"}}},
                        {"next", schema::string("What the person still has to do, if anything")}},
                       {"live", "changed", "liveInputRunning", "audioInput", "next"}),
        editAnnotations(false), [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const bool live = args.value("live", false);
            const bool changed = engine.projectIsLive() != live;
            if (changed) {
                json block = engine.projectBlock("sonic");
                if (!block.is_object()) {
                    block = json::object();
                }
                block["live"] = live;
                if (!live && block.size() == 1) {
                    block = nullptr; // a block that only said "live" goes with it
                }
                if (auto r = engine.applyProjectBlocks({{"sonic", block}}); !r) {
                    return refuse(ToolErrorCode::InvalidArguments, r.error().message, "nothing was changed");
                }
                ctx.changes().note("sonic/live", live ? "on" : "off");
            }
            std::string next;
            if (live && engine.mode() != app::EngineMode::Live) {
                next = "This session has no live input. The project runs live when the person opens it in Studio.";
            } else if (live && !engine.liveSonic()) {
                next = "Live input is not running in this session.";
            } else if (live && !engine.hasLiveInput()) {
                next = "No audio input is open: the person chooses one in Show setup (Audio input). Until then response.* "
                       "follows the project's own audio, if it has any.";
            }
            json out{{"live", engine.projectIsLive()},
                     {"changed", changed},
                     {"liveInputRunning", engine.liveSonic()},
                     {"audioInput", openInput(engine)},
                     {"next", next}};
            return ToolResult::ok(std::move(out), fmt::format("the project is {}{}", live ? "live" : "not live",
                                                              changed ? "" : " already"));
        });

    addTool(
        registry, "midi.list_mappings", "List MIDI mappings and control channels",
        "The project's and the scene's MIDI mappings and named control channels. `madeBy` is person (theirs: learned "
        "or edited), assistant, scene (built in) or rig (their controller setup); `state` says whether a mapping "
        "applies now. Also whether the project is live.",
        schema::object(json::object()),
        schema::object({{"mappings", schema::array(schema::object(json::object(), {}, true), "Every mapping")},
                        {"channels", schema::array(schema::object(json::object(), {}, true),
                                                   "Declared control channels: {name, signal, rest, pickup, mappings}")},
                        {"live", schema::boolean("The project is a live project")},
                        {"liveInputRunning", schema::boolean("Live signals are being computed in this session")},
                        {"audioInput", json{{"type", json::array({"string", "null"})},
                                            {"description", "The audio input that is open"}}}},
                       {"mappings", "channels", "live", "liveInputRunning", "audioInput"}),
        readAnnotations(), [](const json&, ai::ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const control::ControlMap& map = engine.control().map();
            json mappings = json::array();
            for (const auto& r : control::resolveMidiMappings(map, engine.midiSceneKey())) {
                mappings.push_back(mappingJson(*r.binding, r.state, r.by));
            }
            json channels = json::array();
            for (const auto& c : map.channelRests) {
                channels.push_back(channelJson(map, c));
            }
            const auto summary = fmt::format("{} mapping(s), {} channel(s)", mappings.size(), channels.size());
            json out{{"mappings", std::move(mappings)},
                     {"channels", std::move(channels)},
                     {"live", engine.projectIsLive()},
                     {"liveInputRunning", engine.liveSonic()},
                     {"audioInput", openInput(engine)}};
            return ToolResult::ok(std::move(out), summary);
        });

    addTool(
        registry, "midi.recent_controls", "See which MIDI control was just moved",
        "What the person moved on their MIDI devices lately, newest first, one entry per control: `controls` (knobs, "
        "faders, wheels, buttons) and, apart from them, `keys` (notes and key pressure). `kind`, `number` and "
        "`midiChannel` are what midi.add_mapping takes; a kind with `mappable: false` is for the person to learn in "
        "the MIDI panel. `value`, `lowest` and `highest` are as sent (0 to 127, pitch wheel 0 to 16383). `endless` "
        "is a relative knob: map it with `encoder` (absent: ask them to turn it both ways and read again). `mappedTo` "
        "lists what already uses it and who made that. It reads what has already arrived and does not wait: ask the "
        "person to move the control, then call it.",
        schema::object({{"withinSeconds", schema::number("How far back to look (default 30)", 1.0, 600.0)}}),
        schema::object({{"controls", schema::array(schema::object(json::object(), {}, true), "Newest first")},
                        {"keys", schema::array(schema::object(json::object(), {}, true), "Newest first")},
                        {"listening", schema::boolean("A connected device is being listened to")},
                        {"devices", schema::array(schema::string("A device's name"), "The devices listened to")},
                        {"withinSeconds", schema::number("How far back this looked")},
                        {"note", schema::string("Why there is nothing, or cannot be; empty otherwise")}},
                       {"controls", "keys", "listening", "devices", "withinSeconds", "note"}),
        readAnnotations(), recentControls);

    addTool(
        registry, "midi.add_mapping", "Add a MIDI mapping",
        "Map a controller, note, note range, pitch wheel or pressure to a parameter, a macro knob (macros/<name>) or a "
        "control channel. It shows in the MIDI panel like any other, listens to every device, saves with the project "
        "and is one undo step. It is refused if it would take over from a mapping the person made. Refused during a "
        "live show.",
        schema::object(mappingProperties(), {}, true), mappingOutput(), editAnnotations(false),
        [](const json& args, ai::ToolContext& ctx) { return addOrSet(args, ctx, true); });

    json setProperties = mappingProperties();
    setProperties["id"] = schema::string("The mapping (midi.list_mappings)");
    addTool(
        registry, "midi.set_mapping", "Change a MIDI mapping",
        "Change a project or scene mapping; what is not named stays. One the person made (madeBy person) is theirs: "
        "change it only when they asked. The scene's built-in mappings, the controller rig and app actions cannot be "
        "changed.",
        schema::object(std::move(setProperties), {"id"}, true), mappingOutput(), editAnnotations(false),
        [](const json& args, ai::ToolContext& ctx) { return addOrSet(args, ctx, false); });

    addTool(
        registry, "midi.remove_mapping", "Remove a MIDI mapping",
        "Delete a project or scene mapping by id. One the person made (madeBy person) is theirs: remove it only when "
        "they asked. The scene's built-in mappings, the controller rig and app actions cannot be removed.",
        schema::object({{"id", schema::string("The mapping (midi.list_mappings)")}}, {"id"}),
        schema::object({{"removed", schema::object(json::object(), {}, true)},
                        {"remaining", schema::integer("Project and scene mappings left")}},
                       {"removed", "remaining"}),
        editAnnotations(true), [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const std::string id = args.value("id", std::string{});
            control::ControlMap map = engine.control().map();
            const control::MidiBinding* b = map.findMidi(id);
            if (b == nullptr) {
                return refuse(ToolErrorCode::NotFound, fmt::format("no MIDI mapping '{}'", id),
                              "midi.list_mappings gives the ids", json{{"field", "id"}});
            }
            if (b->scope == control::MidiScope::Rig || b->scope == control::MidiScope::Default ||
                b->target.action != control::MidiAction::None) {
                return refuse(ToolErrorCode::PermissionDenied,
                              fmt::format("{} is {}, which is not removed from here", named(*b),
                                          b->scope == control::MidiScope::Rig      ? "in the person's controller rig"
                                          : b->scope == control::MidiScope::Default ? "built into the scene"
                                                                                    : "an app action the person mapped"),
                              "ask the person to change it in the MIDI panel");
            }
            if (!b->invalid() && !control::midiMadeByAssistant(*b)) {
                ctx.warn("midi.persons_mapping",
                         fmt::format("{} was a mapping the person made; it was removed because this call named it", id));
            }
            json removed = mappingOf(engine, map, id);
            const std::string what = named(*b);
            control::removeMidiMapping(map, id);
            if (auto failed = install(engine, map)) {
                return std::move(*failed);
            }
            ctx.changes().note("control/midi/" + id, "removed");
            json out{{"removed", std::move(removed)}, {"remaining", engine.control().map().midiUser.size()}};
            return ToolResult::ok(std::move(out), "removed " + what);
        });

    {
        json args = keyProperties();
        ai::ToolAnnotations edit = editAnnotations(false);
        addTool(
            registry, "midi.add_key_mappings", "Map a note range, key by key",
            "Give every note from `from` to `to` its own mapping to its own target, in one call: {note} in `parameter` "
            "or `control` is the note number. A piano's 88 keys are notes 21 to 108. All or nothing: if one target is "
            "missing or a mapping of the person's would be taken over, none is added. One undo step; saved with the "
            "project.",
            schema::object(std::move(args), {"from", "to"}),
            schema::object({{"added", schema::integer("Mappings added")},
                            {"mappings", schema::array(schema::object(json::object(), {}, true),
                                                       "{note, id, to} for each")}},
                           {"added", "mappings"}),
            std::move(edit), [](const json& a, ai::ToolContext& ctx) { return addKeys(a, ctx); });
    }

    addTool(
        registry, "midi.set_channel", "Declare a control channel",
        "Declare a named control channel, or change its rest. The signal is control.<name> (0 to 1): a route can read "
        "it, and a mapping (midi.add_mapping with `control`) or OSC drives it. Until something does, it holds its "
        "rest. Saved with the project; one undo step.",
        schema::object({{"name", schema::string("The channel, without 'control.'")},
                        {"rest", schema::number("Its value until a knob first moves (default 0; 0.5 for a knob that "
                                                "cuts as well as boosts)",
                                                0.0, 1.0)},
                        {"pickup", schema::boolean("Hold the knob until it reaches the channel's value")}},
                       {"name"}),
        schema::object({{"channel", schema::object(json::object(), {}, true)}}, {"channel"}), editAnnotations(false),
        [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const std::string name = args.value("name", std::string{});
            if (name.empty() || name.starts_with("control.") || name.find_first_of(" /\\") != std::string::npos) {
                return refuse(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a channel name", name),
                              "a short name without 'control.', spaces or slashes", json{{"field", "name"}});
            }
            control::ControlMap map = engine.control().map();
            auto it = std::find_if(map.channelRests.begin(), map.channelRests.end(),
                                   [&](const control::ChannelRest& c) { return c.name == name; });
            const bool added = it == map.channelRests.end();
            if (added) {
                map.channelRests.push_back(control::ChannelRest{.name = name});
                it = map.channelRests.end() - 1;
            }
            it->rest = args.value("rest", it->rest);
            it->pickup = args.value("pickup", it->pickup);
            const json channel = channelJson(map, *it);
            if (auto failed = install(engine, map)) {
                return std::move(*failed);
            }
            ctx.changes().note("control/channels/" + name, added ? "declared" : "changed");
            return ToolResult::ok(json{{"channel", channel}},
                                  fmt::format("{} control.{}", added ? "declared" : "changed", name));
        });

    addTool(
        registry, "midi.remove_channel", "Remove a control channel",
        "Remove a declared control channel. Refused while a mapping drives it or a route reads it, naming them.",
        schema::object({{"name", schema::string("The channel, without 'control.'")}}, {"name"}),
        schema::object({{"removed", schema::string("The channel")}}, {"removed"}), editAnnotations(true),
        [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const std::string name = args.value("name", std::string{});
            control::ControlMap map = engine.control().map();
            if (map.restFor(name) == nullptr) {
                return refuse(ToolErrorCode::NotFound, fmt::format("no declared control channel '{}'", name),
                              "midi.list_mappings shows the channels", json{{"field", "name"}});
            }
            std::vector<std::string> users;
            for (const auto* list : {&map.midi, &map.midiRig, &map.midiUser}) {
                for (const auto& b : *list) {
                    if (b.target.signal == name) {
                        users.push_back("mapping " + named(b));
                    }
                }
            }
            for (const auto& b : map.osc) {
                if (b.target.signal == name) {
                    users.push_back("OSC " + b.address);
                }
            }
            for (const auto& route : engine.modulator().routes()) {
                if (route.source == "control." + name || route.depthSource == "control." + name) {
                    users.push_back(fmt::format("route {} -> {}", route.source, route.target));
                }
            }
            if (!users.empty()) {
                return refuse(ToolErrorCode::Conflict,
                              fmt::format("control.{} is in use: {}", name, fmt::join(users, "; ")),
                              "remove those first");
            }
            std::erase_if(map.channelRests, [&](const control::ChannelRest& c) { return c.name == name; });
            if (auto failed = install(engine, map)) {
                return std::move(*failed);
            }
            ctx.changes().note("control/channels/" + name, "removed");
            return ToolResult::ok(json{{"removed", name}}, "removed control." + name);
        });
}

} // namespace avgen::api
