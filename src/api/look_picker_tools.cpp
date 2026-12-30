// The look picker tools (ADR-3391, ADR-3392): pickers that choose looks and do not repeat one while there is another.
//
//   look_picker.set             makes a picker, or changes the fields given of one (undoable)
//   look_picker.list            the pickers, what each shows and its parameters
//   look_picker.remove          takes one out (undoable)
//   look_picker.save_favourite  keeps a look under a name in the project (undoable)
//   look_picker.control         the performer's hands: next, hold, a lock, a favourite, forget. Changes no project.

#include "api/session.hpp"
#include "api/version.hpp"

#include "ai/tool_context.hpp"
#include "app/engine.hpp"
#include "params/look_picker.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>

namespace avgen::api {

using nlohmann::json;
namespace schema = ai::schema;
using ai::ToolErrorCode;
using ai::ToolResult;
using params::LookPickerSpec;
using params::LookSlotKind;

namespace {

constexpr const char* kBlock = "lookPickers";

ToolResult refuse(ToolErrorCode code, std::string message, std::string recovery, json details = nullptr) {
    return ToolResult::failure(code, std::move(message), std::move(recovery), std::move(details));
}

json anything(const char* description) { return json{{"description", description}}; }

ai::ToolAnnotations editAnnotations() {
    ai::ToolAnnotations a;
    a.mutatesProject = true;
    a.undoable = true;
    a.requiresMainThread = true;
    a.executionClass = ai::ExecutionClass::Rebind;
    return ai::withLive(a, ai::LiveShow::Never, ai::kLiveWhySnapshot);
}

json currentBlock(app::Engine& engine) {
    json block = engine.projectBlock(kBlock);
    return block.is_array() ? block : json::array();
}

std::string names(const app::Engine& engine) {
    std::string out;
    for (const LookPickerSpec& p : engine.lookPickers().specs()) {
        out += (out.empty() ? "'" : ", '") + p.name + "'";
    }
    return out.empty() ? "there is none yet: look_picker.set makes one" : "the pickers: " + out;
}

// The picker a call means: the one named, or the only one.
std::optional<std::string> which(const json& args, const app::Engine& engine) {
    const std::vector<LookPickerSpec> all = engine.lookPickers().specs();
    const std::string name = args.value("name", std::string{});
    if (name.empty()) {
        return all.size() == 1 ? std::optional(all.front().name) : std::nullopt;
    }
    return engine.lookPickers().spec(name) != nullptr ? std::optional(name) : std::nullopt;
}

ToolResult unknown(const json& args, const app::Engine& engine) {
    const std::string name = args.value("name", std::string{});
    return refuse(ToolErrorCode::NotFound,
                  name.empty() ? std::string("say which picker with `name`") : fmt::format("no look picker named '{}'", name), names(engine),
                  json{{"field", "name"}});
}

ToolResult install(ai::ToolContext& ctx, const json& block, const std::string& name, const char* what) {
    app::Engine& engine = ctx.engine();
    if (auto r = engine.applyProjectBlocks({{kBlock, block.empty() ? json() : block}}); !r) {
        return refuse(ToolErrorCode::InvalidArguments, r.error().message, "nothing was changed");
    }
    engine.bumpProjectRevision();
    ctx.changes().note("lookPickers/" + name, what);
    return ToolResult::ok(json::object());
}

// How many different looks there are (as many as a reader cares to know).
std::uint64_t combinations(const LookPickerSpec& spec) {
    std::uint64_t n = 1;
    for (const params::LookSlot& slot : spec.slots) {
        n = std::min<std::uint64_t>(n * std::max<std::size_t>(slot.choices(), 1), 1'000'000'000ull);
    }
    return n;
}

json nowJson(const app::LookPickerStatus& s, const LookPickerSpec& spec) {
    json locked = json::array();
    for (std::size_t i = 0; i < s.locked.size() && i < spec.slots.size(); ++i) {
        if (s.locked[i]) {
            locked.push_back(spec.slots[i].name);
        }
    }
    return {{"look", spec.lookToJson(s.look)}, {"hold", s.hold},         {"locked", locked},
            {"waiting", s.waiting},            {"follows", s.song ? "song" : "live"}, {"remembered", s.remembered}};
}

// What will not do what its author expects, in words.
json warningsFor(app::Engine& engine, const LookPickerSpec& spec) {
    json out = json::array();
    for (const params::LookSlot& slot : spec.slots) {
        for (const params::LookOption& o : slot.options) {
            const auto* layer = o.layer.empty() ? nullptr : engine.shaderLayers().findByName(o.layer);
            if (layer != nullptr && !layer->enabled) {
                out.push_back(fmt::format("the layer '{}' is switched off, so choosing it shows nothing: switch it on with shader.set", o.layer));
            }
        }
    }
    const std::uint64_t looks = combinations(spec);
    if (looks <= static_cast<std::uint64_t>(spec.noRepeat)) {
        out.push_back(fmt::format("there are only {} different looks, so one comes back after at most {} (noRepeat is {}): add options or slots",
                                  looks, looks, spec.noRepeat));
    }
    if (spec.triggers.empty() && spec.every <= 0.0f && spec.everyBars <= 0) {
        out.push_back("nothing changes the look by itself: give triggers, every or everyBars, or key " + fmt::format("picker/{}/next", spec.name) +
                      " on the timeline");
    }
    for (const params::LookTrigger& t : spec.triggers) {
        if (!engine.signals().find(t.signal)) {
            out.push_back(fmt::format("no signal is named '{}' now: signals.list names them", t.signal));
        } else if (!engine.lookSignalInSong(t.signal)) {
            out.push_back(fmt::format("'{}' exists only live: with a song playing it changes the look in Studio, and a render does not hear it", t.signal));
        }
    }
    if (!spec.energySignal.empty() && !engine.signals().find(spec.energySignal)) {
        out.push_back(fmt::format("no signal is named '{}' now: signals.list names them", spec.energySignal));
    }
    return out;
}

const char* kDescription =
    "Make a look picker, or change one: something that changes the show's look by itself and does not repeat itself. Use it "
    "when a set should keep evolving for hours, or when the person asks for variety without choosing every look. A look is one "
    "choice for each `slot`. A slot of kind `layers` chooses among shader layers and crossfades between them by their opacity "
    "(an option with no layer shows none of them; leave the layers switched on). Kind `values` chooses a value for one parameter "
    "from a list (a palette's palette/select, a harmony wheel, a blend mode; it is cut unless `blend`). Kind `range` draws a number "
    "between `min` and `max`. At each trigger it draws `candidates` looks and takes the one least like the recent ones; a look among "
    "the last `noRepeat` is never shown again while there is an unused one. Triggers: `triggers` [{signal, threshold}], any signal of "
    "signals.list rising through its threshold (beat.phrasePulse, section.change, a MIDI pad's control signal); `every` seconds; "
    "`everyBars`; or keys on the timeline parameter picker/<name>/next. `minHold` is the least seconds between changes, `transition` "
    "how long one takes, `startOn` now, beat or bar. Options take `weight` (0: only by hand), `family` (alike ones: seldom twice "
    "running) and `energy` 0..1, which `energy` {signal, bias} matches to the music. `start` is the first look. In a song the looks "
    "are a function of the seed and the song: a scrub and a render show what the play shows. With live input it remembers earlier "
    "shows. To change a picker give its name and only the fields that change; `slots`, `triggers` and `favourites` are replaced "
    "whole. One undo step. `dryRun` changes nothing.";

} // namespace

void registerLookPickerTools(ai::ToolRegistry& registry) {
    // ---- look_picker.set ------------------------------------------------------------------------------------------
    {
        ai::Tool tool;
        tool.definition.name = "look_picker.set";
        tool.definition.title = "Make or change a look picker";
        tool.definition.description = kDescription;
        const json option = schema::object(
            {{"name", schema::string("Its name in the slot (left out: the layer's name, or the value)")},
             {"layer", schema::string("Kind layers: the shader layer; left out, none of the slot's layers shows")},
             {"value", anything("Kind values: a number, or a list of one number per component")},
             {"weight", schema::number("How often it is drawn against the others (default 1; 0: only by hand)", 0.0)},
             {"family", schema::string("Options of one family are alike")},
             {"energy", schema::number("The energy of the music it suits, 0 to 1", 0.0, 1.0)}});
        const json slot = schema::object(
            {{"name", schema::string("The slot's name (at most 40 characters)")},
             {"kind", schema::string("What it chooses", {"layers", "values", "range"})},
             {"parameter", schema::string("Kinds values and range: the parameter it drives")},
             {"options", schema::array(option, "Kinds layers and values: what there is to choose from")},
             {"min", schema::number("Kind range: the least")},
             {"max", schema::number("Kind range: the most")},
             {"steps", schema::integer("Kind range: two numbers in one step count as the same (default 8)", 1, 256)},
             {"whole", schema::boolean("Kind range: whole numbers only (set by itself for a parameter that takes only those)")},
             {"blend", schema::boolean("Kind values: move to the value over the transition instead of at once")},
             {"locked", schema::boolean("Starts locked: it stays as it is while the others change")},
             {"weight", schema::number("How much of a look this slot is, when two are compared (default 1)", 0.0)}},
            {"name", "kind"});
        const json trigger = schema::object({{"signal", schema::string("A signal of signals.list")},
                                             {"threshold", schema::number("Default 0.5")}},
                                            {"signal"});
        tool.definition.inputSchema = schema::object(
            {{"name", schema::string("The picker (at most 40 characters)")},
             {"slots", schema::array(slot, "What a look is made of; needed for a new picker")},
             {"triggers", schema::array(trigger, "Signals that change the look")},
             {"every", schema::number("Change after this many seconds (0: no timer)", 0.0)},
             {"everyBars", schema::integer("Change after this many bars (0: no)", 0, 1024)},
             {"minHold", schema::number("The least seconds a look stays (default 8)", 0.0)},
             {"transition", schema::number("Seconds a look takes to come in (default 4)", 0.0, 120.0)},
             {"startOn", schema::string("When a change begins (default now)", {"now", "beat", "bar"})},
             {"noRepeat", schema::integer("A look among the last this many is not shown again (default 24)", 1, 256)},
             {"candidates", schema::integer("Looks drawn at each change, to choose from (default 12)", 1, 64)},
             {"seed", schema::integer("Another seed is another evening", 0)},
             {"energy", anything("{signal, bias 0..1}: prefer options whose energy is near the signal; null for none")},
             {"hold", schema::boolean("Starts held: nothing changes by itself")},
             {"keepMemory", schema::boolean("With live input, remember the looks of earlier shows (default true)")},
             {"start", anything("The first look, {slot: option or number}; null lets it pick")},
             {"favourites", schema::array(anything("{name, look}"), "Looks to go to by hand")},
             {"dryRun", schema::boolean("Check only; change nothing")}},
            {"name"});
        tool.definition.outputSchema = schema::object(
            {{"name", schema::string("The picker")},
             {"created", schema::boolean("It was not there before")},
             {"changed", schema::boolean("The project was changed")},
             {"dryRun", schema::boolean("Nothing was changed")},
             {"picker", anything("The picker as the project now has it")},
             {"looks", schema::integer("How many different looks it can make")},
             {"warnings", schema::array(schema::string("in words"), "What may not do what you expect")}},
            {"name", "created", "changed", "dryRun", "picker", "looks", "warnings"}, true);
        tool.definition.annotations = editAnnotations();
        tool.definition.since = kApiLevel;
        tool.execute = [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const std::string name = args.value("name", std::string{});
            const bool dryRun = args.value("dryRun", false);
            json block = currentBlock(engine);
            const auto at = std::find_if(block.begin(), block.end(), [&](const json& p) { return p.value("name", std::string{}) == name; });
            const bool created = at == block.end();
            json picker = created ? json::object() : *at;
            for (const auto& [key, value] : args.items()) {
                if (key == "dryRun") {
                    continue;
                }
                if (value.is_null()) {
                    picker.erase(key);
                } else {
                    picker[key] = value;
                }
            }
            if (args.contains("slots") && picker.contains("slots") && picker["slots"].is_array()) {
                for (json& slot : picker["slots"]) {
                    if (!slot.is_object() || !slot.contains("parameter") || !slot["parameter"].is_string()) {
                        continue;
                    }
                    const std::string path = slot["parameter"].get<std::string>();
                    const params::IParameter* p = engine.params().find(path);
                    if (p == nullptr) {
                        return refuse(ToolErrorCode::NotFound, fmt::format("no parameter '{}'", path), "parameter.list names them",
                                      json{{"field", "slots"}});
                    }
                    if (slot.value("kind", std::string{}) == "range" && !slot.contains("whole") &&
                        (p->kind() == params::ParamKind::Int || p->kind() == params::ParamKind::Bool)) {
                        slot["whole"] = true;
                    }
                }
            }
            auto spec = LookPickerSpec::fromJson(picker);
            if (!spec) {
                return refuse(ToolErrorCode::InvalidArguments, spec.error().message,
                              created && !args.contains("slots") ? "a new picker needs `slots`" : "correct the field and call again");
            }
            for (const params::LookSlot& slot : spec->slots) {
                for (const params::LookOption& o : slot.options) {
                    if (o.layer.empty()) {
                        continue;
                    }
                    const auto* layer = engine.shaderLayers().findByName(o.layer);
                    if (layer == nullptr || layer->opacityParam == nullptr) {
                        return refuse(ToolErrorCode::NotFound,
                                      layer == nullptr ? fmt::format("no shader layer named '{}'", o.layer)
                                                       : fmt::format("'{}' is a surface shader, which does not fade", o.layer),
                                      "shader.list names the layers; shader.add puts one in", json{{"field", "slots"}});
                    }
                }
            }
            const json before = block;
            if (created) {
                block.push_back(spec->toJson());
            } else {
                *at = spec->toJson();
            }
            if (auto r = engine.checkProjectBlock(kBlock, block); !r) {
                return refuse(ToolErrorCode::InvalidArguments, r.error().message, "correct the field and call again");
            }
            json out{{"name", name},     {"created", created}, {"changed", false},
                     {"dryRun", dryRun}, {"picker", spec->toJson()}, {"looks", combinations(*spec)},
                     {"warnings", warningsFor(engine, *spec)}};
            if (dryRun) {
                return ToolResult::ok(std::move(out), fmt::format("dry run: '{}' would be {}", name, created ? "made" : "changed"));
            }
            if (block == before) {
                return ToolResult::ok(std::move(out), fmt::format("'{}' is already so", name));
            }
            if (ToolResult applied = install(ctx, block, name, created ? "created" : "changed"); !applied.success) {
                return applied;
            }
            out["changed"] = true;
            return ToolResult::ok(std::move(out), fmt::format("look picker '{}' {}", name, created ? "made" : "changed"));
        };
        registry.add(std::move(tool));
    }

    // ---- look_picker.list -----------------------------------------------------------------------------------------
    {
        ai::Tool tool;
        tool.definition.name = "look_picker.list";
        tool.definition.title = "List the look pickers";
        tool.definition.description =
            "The project's look pickers: each one's definition, and in `now` the look that shows, whether it is held, its locked slots, "
            "whether a change is waiting for its beat, and whether the looks follow the song (the same at every play) or are live. "
            "`parameters` are the ones a MIDI mapping or a timeline key can move: next (a button), hold, favourite, transition, minHold "
            "and lock/<slot>. They are the performer's: a save does not keep them.";
        tool.definition.inputSchema = schema::object(json::object());
        tool.definition.outputSchema = schema::object(
            {{"pickers", schema::array(anything("{name, looks, picker, now: {look, hold, locked, waiting, follows, remembered}, parameters, warnings}"),
                                       "The pickers")}},
            {"pickers"}, true);
        ai::ToolAnnotations a;
        a.readOnly = true;
        a.idempotent = true;
        a.requiresMainThread = true;
        tool.definition.annotations = ai::withLive(a, ai::LiveShow::Safe);
        tool.definition.since = kApiLevel;
        tool.execute = [](const json&, ai::ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            json out = json::array();
            for (const app::LookPickerStatus& s : engine.lookPickers().status()) {
                const LookPickerSpec& spec = *engine.lookPickers().spec(s.name);
                const std::string base = "picker/" + s.name + "/";
                json parameters = json::array();
                for (const char* leaf : {"next", "hold", "favourite", "transition", "minHold"}) {
                    parameters.push_back(base + leaf);
                }
                for (const params::LookSlot& slot : spec.slots) {
                    parameters.push_back(base + "lock/" + slot.name);
                }
                out.push_back({{"name", s.name},
                               {"looks", combinations(spec)},
                               {"picker", spec.toJson()},
                               {"now", nowJson(s, spec)},
                               {"parameters", std::move(parameters)},
                               {"warnings", warningsFor(engine, spec)}});
            }
            const std::size_t n = out.size();
            return ToolResult::ok(json{{"pickers", std::move(out)}}, fmt::format("{} look picker(s)", n));
        };
        registry.add(std::move(tool));
    }

    // ---- look_picker.remove ---------------------------------------------------------------------------------------
    {
        ai::Tool tool;
        tool.definition.name = "look_picker.remove";
        tool.definition.title = "Remove a look picker";
        tool.definition.description =
            "Take a look picker out of the project. What it drove goes back to its own values: every layer it chose among shows at its own "
            "opacity, so switch off the ones that should not. One undo step.";
        tool.definition.inputSchema = schema::object({{"name", schema::string("The picker")}}, {"name"});
        tool.definition.outputSchema =
            schema::object({{"name", schema::string("The picker")}, {"changed", schema::boolean("The project was changed")}}, {"name", "changed"}, true);
        tool.definition.annotations = editAnnotations();
        tool.definition.annotations.destructive = true;
        tool.definition.since = kApiLevel;
        tool.execute = [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const auto name = which(args, engine);
            if (!name) {
                return unknown(args, engine);
            }
            json block = currentBlock(engine);
            block.erase(std::remove_if(block.begin(), block.end(), [&](const json& p) { return p.value("name", std::string{}) == *name; }), block.end());
            if (ToolResult applied = install(ctx, block, *name, "removed"); !applied.success) {
                return applied;
            }
            return ToolResult::ok(json{{"name", *name}, {"changed", true}}, fmt::format("removed the look picker '{}'", *name));
        };
        registry.add(std::move(tool));
    }

    // ---- look_picker.save_favourite -------------------------------------------------------------------------------
    {
        ai::Tool tool;
        tool.definition.name = "look_picker.save_favourite";
        tool.definition.title = "Save a favourite look";
        tool.definition.description =
            "Keep a look of a picker under a name in the project, to go back to with look_picker.control or a MIDI pad on "
            "picker/<name>/favourite (its number in the list). Without `look` it is the one that shows now. A name that is there "
            "is replaced. One undo step.";
        tool.definition.inputSchema = schema::object({{"name", schema::string("The picker (left out: the only one)")},
                                                      {"favourite", schema::string("The favourite's name (left out: \"Look 1\", \"Look 2\", ...)")},
                                                      {"look", anything("{slot: option or number}; a slot left out stays as it is when the favourite is called")}});
        tool.definition.outputSchema = schema::object({{"name", schema::string("The picker")},
                                                       {"favourite", schema::string("Its name")},
                                                       {"number", schema::integer("Its number in the list, from 1")},
                                                       {"look", anything("The look")}},
                                                      {"name", "favourite", "number", "look"}, true);
        tool.definition.annotations = editAnnotations();
        tool.definition.since = kApiLevel;
        tool.execute = [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const auto name = which(args, engine);
            if (!name) {
                return unknown(args, engine);
            }
            LookPickerSpec spec = *engine.lookPickers().spec(*name);
            params::LookFavourite favourite;
            favourite.name = args.value("favourite", std::string{});
            const auto named = [&](const std::string& n) {
                return std::find_if(spec.favourites.begin(), spec.favourites.end(), [&](const auto& f) { return f.name == n; });
            };
            if (favourite.name.empty()) {
                favourite.name = spec.freeFavouriteName();
            }
            if (args.contains("look") && !args.at("look").is_null()) {
                std::vector<std::string> strange;
                favourite.look = spec.lookFromJson(args.at("look"), &strange);
                if (!strange.empty()) {
                    return refuse(ToolErrorCode::InvalidArguments, fmt::format("the picker has no {}", strange.front()),
                                  "look_picker.list gives its slots and options", json{{"field", "look"}});
                }
            } else {
                for (const app::LookPickerStatus& s : engine.lookPickers().status()) {
                    if (s.name == *name) {
                        favourite.look = s.look;
                    }
                }
            }
            auto at = named(favourite.name);
            if (at == spec.favourites.end()) {
                spec.favourites.push_back(favourite);
                at = spec.favourites.end() - 1;
            } else {
                *at = favourite;
            }
            const auto number = static_cast<int>(at - spec.favourites.begin()) + 1;
            json block = currentBlock(engine);
            for (json& p : block) {
                if (p.value("name", std::string{}) == *name) {
                    p = spec.toJson();
                }
            }
            if (ToolResult applied = install(ctx, block, *name, "favourite saved"); !applied.success) {
                return applied;
            }
            return ToolResult::ok(json{{"name", *name}, {"favourite", favourite.name}, {"number", number}, {"look", spec.lookToJson(favourite.look)}},
                                  fmt::format("'{}' saved", favourite.name));
        };
        registry.add(std::move(tool));
    }

    // ---- look_picker.control --------------------------------------------------------------------------------------
    {
        ai::Tool tool;
        tool.definition.name = "look_picker.control";
        tool.definition.title = "Play a look picker";
        tool.definition.description =
            "What a performer does with a look picker, now: `next` brings another look, `hold` and `release` stop and restart its own "
            "changes, `lock` and `unlock` keep one `slot` as it is, `favourite` goes to a saved look by name or number, `forget` empties "
            "its memory of the looks shown. The project is not changed. While a song plays, any of these takes the picker over: it goes on "
            "from there by itself until the playhead is moved, and then the song's looks are back.";
        tool.definition.inputSchema = schema::object(
            {{"name", schema::string("The picker (left out: the only one)")},
             {"action", schema::string("What to do", {"next", "hold", "release", "lock", "unlock", "favourite", "forget"})},
             {"slot", schema::string("lock and unlock: the slot")},
             {"favourite", anything("favourite: its name, or its number from 1")}},
            {"action"});
        tool.definition.outputSchema = schema::object(
            {{"name", schema::string("The picker")}, {"action", schema::string("What was done; a look begins to come in on the next frame")}},
            {"name", "action"}, true);
        ai::ToolAnnotations a;
        a.mutatesSession = true;
        a.requiresMainThread = true;
        a.executionClass = ai::ExecutionClass::Session;
        tool.definition.annotations = ai::withLive(a, ai::LiveShow::Safe);
        tool.definition.since = kApiLevel;
        tool.execute = [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            app::LookPickers& pickers = engine.lookPickers();
            const auto name = which(args, engine);
            if (!name) {
                return unknown(args, engine);
            }
            const LookPickerSpec& spec = *pickers.spec(*name);
            const std::string action = args.value("action", std::string{});
            if (action == "next") {
                static_cast<void>(pickers.next(*name));
            } else if (action == "hold" || action == "release") {
                static_cast<void>(pickers.setHold(*name, action == "hold"));
            } else if (action == "forget") {
                static_cast<void>(pickers.forget(*name));
            } else if (action == "lock" || action == "unlock") {
                if (!pickers.setLocked(*name, args.value("slot", std::string{}), action == "lock")) {
                    std::string slots;
                    for (const params::LookSlot& s : spec.slots) {
                        slots += (slots.empty() ? "" : ", ") + s.name;
                    }
                    return refuse(ToolErrorCode::NotFound, "say which slot", "its slots: " + slots, json{{"field", "slot"}});
                }
            } else {
                const json wanted = args.value("favourite", json());
                std::string there;
                const params::LookFavourite* found = nullptr;
                for (std::size_t i = 0; i < spec.favourites.size(); ++i) {
                    const params::LookFavourite& f = spec.favourites[i];
                    there += fmt::format("{}{} '{}'", there.empty() ? "" : ", ", i + 1, f.name);
                    if ((wanted.is_string() && wanted.get<std::string>() == f.name) ||
                        (wanted.is_number_integer() && wanted.get<std::int64_t>() == static_cast<std::int64_t>(i) + 1)) {
                        found = &f;
                    }
                }
                if (found == nullptr) {
                    return refuse(ToolErrorCode::NotFound, "no such favourite",
                                  there.empty() ? "it has none: look_picker.save_favourite keeps one" : "its favourites: " + there,
                                  json{{"field", "favourite"}});
                }
                static_cast<void>(pickers.go(*name, found->look));
            }
            return ToolResult::ok(json{{"name", *name}, {"action", action}}, fmt::format("{}: {}", *name, action));
        };
        registry.add(std::move(tool));
    }
}

} // namespace avgen::api
