// Words and simple shapes over the picture (ADR-3393, over ADR-083's layers).
//
//   overlay.text     puts words over the picture, or changes the fields given of one (undoable)
//   overlay.shape   the same for a rectangle, an ellipse or a line: a frame, a rule, a plate behind words (undoable)
//   overlay.picture the same for a PNG or JPEG of the project: a logo, a wordmark (undoable, ADR-3410)
//   overlay.list    every such layer: whose it is, its values, its parameters, the font it is really drawn with
//   overlay.remove  takes one out (undoable)
//
// A name finds only the layers these tools made. One the person made in the app, whatever its name, is reached by its
// id, so nobody's title is changed because two things were called the same.

#include "api/asset_root.hpp"
#include "api/session.hpp"
#include "api/version.hpp"

#include "ai/tool_context.hpp"
#include "app/engine.hpp"
#include "comp/font.hpp"
#include "comp/glyph_atlas.hpp"
#include "seq/layer_sink.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <filesystem>

namespace avgen::api {

using nlohmann::json;
namespace schema = ai::schema;
using ai::ToolErrorCode;
using ai::ToolResult;

namespace {

constexpr const char* kBlock = "composition";
constexpr std::size_t kMaxLayers = 128;
constexpr std::size_t kMaxText = 1000; // the Composition panel's field holds 1,023
constexpr double kSpread = comp::GlyphAtlas::kSpreadEm;

ToolResult refuse(ToolErrorCode code, std::string message, std::string recovery, json details = nullptr) {
    return ToolResult::failure(code, std::move(message), std::move(recovery), std::move(details));
}

ai::ToolAnnotations editAnnotations() {
    ai::ToolAnnotations a;
    a.mutatesProject = true;
    a.undoable = true;
    a.requiresMainThread = true;
    a.executionClass = ai::ExecutionClass::Rebind;
    return ai::withLive(a, ai::LiveShow::Never, ai::kLiveWhySnapshot);
}

json anything(const char* description) { return json{{"description", description}}; }
json pair(const char* description) { return schema::array(schema::number("number"), description, 2, 2); }
json colour(const char* description) { return schema::array(schema::number("0 to 1", 0.0, 1.0), description, 3, 4); }

json currentBlock(app::Engine& engine) {
    json block = engine.projectBlock(kBlock);
    if (!block.is_object()) {
        block = json{{"version", comp::LayerStack::kFormatVersion}, {"layers", json::array()}};
    }
    return block;
}

const char* ownerOf(const comp::Layer& layer) {
    if (seq::CompositionLayerSink::ownedName(layer.name)) {
        return "sequence";
    }
    return layer.madeBy == comp::kMadeByAssistant ? "assistant" : "person";
}

std::string folded(std::string_view s) {
    std::string out;
    for (const char c : s) {
        if (c != ' ' && c != '-') {
            out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
    }
    return out;
}

// How many letters two names differ by.
std::size_t distance(const std::string& a, const std::string& b) {
    std::vector<std::size_t> row(b.size() + 1);
    for (std::size_t j = 0; j <= b.size(); ++j) {
        row[j] = j;
    }
    for (std::size_t i = 1; i <= a.size(); ++i) {
        std::size_t diagonal = row[0];
        row[0] = i;
        for (std::size_t j = 1; j <= b.size(); ++j) {
            const std::size_t above = row[j];
            row[j] = std::min({row[j] + 1, row[j - 1] + 1, diagonal + (a[i - 1] == b[j - 1] ? 0u : 1u)});
            diagonal = above;
        }
    }
    return row[b.size()];
}

json nearestFonts(const std::string& wanted) {
    const std::string w = folded(wanted);
    std::vector<std::pair<std::size_t, std::string>> all;
    for (const std::string& family : comp::fontBackend().families()) {
        const std::string f = folded(family);
        const bool inside = !w.empty() && (f.find(w) != std::string::npos || w.find(f) != std::string::npos ||
                                           (family == comp::kSystemFontFamily && w.starts_with("sfpro")));
        all.emplace_back(inside ? 0 : distance(w, f), family);
    }
    std::sort(all.begin(), all.end());
    json out = json::array();
    for (std::size_t i = 0; i < all.size() && i < 6; ++i) {
        out.push_back(all[i].second);
    }
    return out;
}

json fontJson(const comp::FontDesc& font) {
    const comp::FontResolution r = comp::fontBackend().resolve(font);
    json out{{"asked", font.postScriptName.empty() ? font.family : font.postScriptName}, {"drawn", r.postScriptName}, {"substituted", r.substituted}};
    if (!r.available) {
        out["drawn"] = nullptr;
    }
    return out;
}

json layerJson(app::Engine& engine, const comp::Layer& layer) {
    json values = layer.toJson();
    json parameters = json::object();
    const std::string prefix = layer.parameterPath("");
    for (const std::string& path : layer.parameterPaths()) {
        const std::string property = path.substr(prefix.size());
        parameters[property] = path;
        if (const params::IParameter* p = engine.params().find(path); p != nullptr) {
            json v = json::array();
            for (std::size_t c = 0; c < p->componentCount(); ++c) {
                v.push_back(p->baseComponent(c));
            }
            values[property] = p->componentCount() == 1 ? v[0] : v;
        }
    }
    values.erase("madeBy");
    values["owner"] = ownerOf(layer);
    values["parameters"] = std::move(parameters);
    const comp::Layer::Bounds box = layer.onPicture(engine.layers().reference);
    values["box"] = {{"left", box.left}, {"top", box.top}, {"right", box.right}, {"bottom", box.bottom}};
    values["showing"] = layer.enabled && layer.liveAt(engine.timelineClock().seconds);
    if (const auto* text = dynamic_cast<const comp::TextLayer*>(&layer)) {
        values["font"] = fontJson(text->font());
    }
    if (const auto* picture = dynamic_cast<const comp::PictureLayer*>(&layer)) {
        if (const auto drawn = picture->picture()) {
            values["pixels"] = {drawn->fileWidth, drawn->fileHeight};
            if (!drawn->notes.empty()) {
                values["notes"] = drawn->notes;
            }
        } else {
            values["problem"] = picture->problem();
        }
    }
    return values;
}

// The layer a call means. A name finds only the assistant's own.
const comp::Layer* find(app::Engine& engine, const json& args) {
    if (args.contains("id") && args["id"].is_number_integer()) {
        return engine.layers().find(args["id"].get<std::uint32_t>());
    }
    const std::string name = args.value("name", std::string{});
    for (const auto& layer : engine.layers().layers()) {
        if (layer->name == name && layer->madeBy == comp::kMadeByAssistant && !seq::CompositionLayerSink::ownedName(name)) {
            return layer.get();
        }
    }
    return nullptr;
}

const comp::Layer* another(app::Engine& engine, const std::string& name) {
    for (const auto& layer : engine.layers().layers()) {
        if (layer->name == name) {
            return layer.get();
        }
    }
    return nullptr;
}

ToolResult install(ai::ToolContext& ctx, const json& block, const std::string& name, const char* what) {
    app::Engine& engine = ctx.engine();
    if (auto r = engine.applyProjectBlocks({{kBlock, block.at("layers").empty() ? json() : block}}); !r) {
        return refuse(ToolErrorCode::InvalidArguments, r.error().message, "nothing was changed");
    }
    engine.bumpProjectRevision();
    ctx.changes().note("composition/" + name, what);
    return ToolResult::ok(json::object());
}

ToolResult sequences(const comp::Layer& layer) {
    return refuse(ToolErrorCode::Conflict, fmt::format("'{}' belongs to the sequence", layer.name),
                  "document.patch {document: project} changes it, under /sequence/overlays, where its words are `content`", json{{"field", "id"}, {"tool", "document.patch"}});
}

// Words wider or taller than the picture, or with nothing to draw them by.
json warningsFor(app::Engine& engine, const json& layer) {
    json out = json::array();
    if (layer.value("opacity", 1.0) <= 0.0) {
        out.push_back("its opacity is 0, so it does not show until something raises it");
    }
    if (layer.value("kind", std::string{}) == "picture") {
        if (const auto picture = comp::loadPicture(layer.value("file", std::string{}))) {
            for (const std::string& note : (*picture)->notes) {
                out.push_back(note);
            }
            const float tall = layer.value("size", 0.3f) * layer.at("scale").at(1).get<float>();
            if (tall * 1080.0f > static_cast<float>((*picture)->fileHeight) * 1.5f) {
                out.push_back(fmt::format("the file is {} pixels tall and is drawn larger than that: it will look soft", (*picture)->fileHeight));
            }
        } else {
            out.push_back(fmt::format("it draws nothing: {}", picture.error().message));
        }
        return out;
    }
    if (layer.value("kind", std::string{}) != "text") {
        return out;
    }
    comp::FontBackend& fonts = comp::fontBackend();
    if (!fonts.available()) {
        out.push_back("this machine draws no text: the words are kept and show where AV Gen has fonts");
        return out;
    }
    auto font = comp::FontDesc::fromJson(layer.at("font"));
    if (!font) {
        return out;
    }
    if (const auto shaped = fonts.shape(*font, layer.value("text", std::string{})); shaped) {
        float width = 0.0f;
        for (const float w : shaped->lineWidths) {
            width = std::max(width, w);
        }
        const comp::Frame& frame = engine.layers().reference;
        const float wide = width * layer.value("size", 0.09f) * layer.at("scale").at(0).get<float>() / frame.aspect();
        if (wide > 1.0f) {
            out.push_back(fmt::format("the words are {:.1f} times as wide as the picture: make `size` smaller or break the line", wide));
        }
    }
    return out;
}

// overlay.text and overlay.shape: make the layer, or change the fields given.
ToolResult put(const json& args, ai::ToolContext& ctx, const char* kind) {
    app::Engine& engine = ctx.engine();
    const bool dryRun = args.value("dryRun", false);
    const bool byId = args.contains("id");
    const std::string name = args.value("name", std::string{});
    if (!byId && name.empty()) {
        return refuse(ToolErrorCode::InvalidArguments, "say which with `name`", "a new name makes a new layer", json{{"field", "name"}});
    }
    if (seq::CompositionLayerSink::ownedName(name)) {
        return refuse(ToolErrorCode::InvalidArguments, fmt::format("a name that begins with '{}' is the sequence's", seq::CompositionLayerSink::kPrefix),
                      "choose another name", json{{"field", "name"}});
    }
    const comp::Layer* there = find(engine, args);
    if (there != nullptr && seq::CompositionLayerSink::ownedName(there->name)) {
        return sequences(*there);
    }
    if (byId && there == nullptr) {
        return refuse(ToolErrorCode::NotFound, fmt::format("no layer has the id {}", args["id"].dump()), "overlay.list gives the ids", json{{"field", "id"}});
    }
    if (there == nullptr) {
        if (const comp::Layer* theirs = another(engine, name)) {
            return refuse(ToolErrorCode::Conflict, fmt::format("the person has a layer named '{}'", name),
                          fmt::format("choose another name, or give id {} to change theirs", theirs->id), json{{"field", "name"}, {"id", theirs->id}});
        }
        if (engine.layers().size() >= kMaxLayers) {
            return refuse(ToolErrorCode::InvalidArguments, fmt::format("there are {} layers already", kMaxLayers), "remove some with overlay.remove");
        }
    } else if (std::string_view(comp::layerKindName(there->kind())) != kind) {
        return refuse(ToolErrorCode::InvalidArguments,
                      fmt::format("'{}' is a {} layer", there->name, comp::layerKindName(there->kind())),
                      fmt::format("overlay.{} changes it", comp::layerKindName(there->kind())));
    }
    std::string file; // ADR-3410
    if (std::string_view(kind) == "picture") {
        if (there == nullptr && !args.contains("file")) {
            return refuse(ToolErrorCode::InvalidArguments, "a new picture needs `file`", "name a PNG or JPEG of the project", json{{"field", "file"}});
        }
        if (args.contains("file")) {
            const std::string given = args.at("file").get<std::string>();
            const auto resolved = ctx.paths().forRead(given);
            if (!resolved) {
                return ToolResult::failure(resolved.error());
            }
            std::error_code ec;
            const std::filesystem::path folder = ctx.paths().projectFolder();
            if (folder.empty() || !ctx.paths().namedInside(*resolved) ||
                classifyReference(folder, *resolved).scope == ReferenceScope::External) {
                return refuse(ToolErrorCode::PermissionDenied, fmt::format("'{}' is outside the project; a picture layer takes the project's own files", given),
                              "put it in the project first (asset.import copies one into assets/textures), then name it", json{{"field", "file"}, {"path", given}});
            }
            if (!std::filesystem::is_regular_file(*resolved, ec)) {
                return refuse(ToolErrorCode::NotFound, fmt::format("'{}' is not a file", given), "name a PNG or JPEG of the project", json{{"field", "file"}, {"path", given}});
            }
            if (auto read = comp::loadPicture(*resolved); !read) {
                return refuse(ToolErrorCode::InvalidArguments, fmt::format("'{}' cannot be used: {}", given, read.error().message),
                              "export it as a PNG with transparency", json{{"field", "file"}, {"path", given}});
            }
            file = resolved->generic_string();
        }
    }
    const bool words = std::string_view(kind) == "text";
    if (there == nullptr && words && args.value("text", std::string{}).empty()) {
        return refuse(ToolErrorCode::InvalidArguments, "new words need `text`", "give the words", json{{"field", "text"}});
    }
    if (words && args.value("text", std::string{}).size() > kMaxText) {
        return refuse(ToolErrorCode::InvalidArguments, fmt::format("`text` is over {} bytes", kMaxText), "split it over several layers", json{{"field", "text"}});
    }

    json block = currentBlock(engine);
    json& layers = block["layers"];
    json layer;
    std::size_t at = layers.size();
    if (there != nullptr) {
        for (std::size_t i = 0; i < layers.size(); ++i) {
            if (layers[i].value("id", 0u) == there->id) {
                at = i;
                layer = layers[i];
            }
        }
    } else {
        layer = words ? comp::TextLayer().toJson() : std::string_view(kind) == "shape" ? comp::ShapeLayer().toJson() : comp::PictureLayer().toJson();
        std::uint32_t id = 0;
        for (const auto& l : engine.layers().layers()) {
            id = std::max(id, l->id);
        }
        layer["id"] = id + 1;
        layer["madeBy"] = comp::kMadeByAssistant;
    }
    for (const auto& [key, value] : args.items()) {
        if (key != "id" && key != "dryRun" && key != "order" && key != "font" && key != "weight" && key != "italic") {
            layer[key] = value;
        }
    }
    if (!file.empty()) {
        layer["file"] = file;
    }
    if (words && (args.contains("font") || args.contains("weight") || args.contains("italic"))) {
        auto parsed = comp::FontDesc::fromJson(layer.at("font"));
        comp::FontDesc font = parsed ? *parsed : comp::FontDesc{};
        font.weight = args.value("weight", font.weight);
        font.italic = args.value("italic", font.italic);
        font.postScriptName.clear();
        if (args.contains("font")) {
            font.family = args.at("font").get<std::string>();
            if (const std::string asked = folded(font.family); asked == "system" || asked == "systemfont" || asked == "sanfrancisco") {
                font.family = comp::kSystemFontFamily;
            }
            comp::FontBackend& fonts = comp::fontBackend();
            if (fonts.available() && fonts.resolve(font).substituted) {
                comp::FontDesc exact = font; // a face's own name, "HelveticaNeue-Bold"
                exact.postScriptName = font.family;
                const comp::FontResolution r = fonts.resolve(exact);
                if (r.substituted) {
                    return refuse(ToolErrorCode::NotFound, fmt::format("no font named '{}' is installed", font.family),
                                  "use one of details.nearest, or look for one with overlay.list {fonts: \"part of a name\"}",
                                  json{{"field", "font"}, {"nearest", nearestFonts(font.family)}});
                }
                font = exact;
                font.family = r.family;
            }
        }
        layer["font"] = font.toJson();
    }
    const json before = block;
    if (at == layers.size()) {
        layers.push_back(layer);
    } else {
        layers[at] = layer;
    }
    if (const std::string order = args.value("order", std::string{}); !order.empty()) {
        layers.erase(layers.begin() + static_cast<std::ptrdiff_t>(at));
        layers.insert(order == "bottom" ? layers.begin() : layers.end(), layer);
    }
    if (auto r = engine.checkProjectBlock(kBlock, block); !r) {
        return refuse(ToolErrorCode::InvalidArguments, r.error().message, "correct the field and call again");
    }
    const std::uint32_t id = layer.at("id").get<std::uint32_t>();
    json out{{"id", id}, {"name", layer.at("name")}, {"created", there == nullptr}, {"changed", false}, {"dryRun", dryRun}, {"warnings", warningsFor(engine, layer)}};
    if (dryRun) {
        return ToolResult::ok(std::move(out), "dry run: nothing was changed");
    }
    if (block != before) {
        const bool created = there == nullptr;
        if (ToolResult applied = install(ctx, block, layer.at("name").get<std::string>(), created ? "created" : "changed"); !applied.success) {
            return applied;
        }
        out["changed"] = true;
    }
    static_cast<void>(engine.layers().build(engine.layers().reference, engine.timelineClock().seconds)); // measures the words
    out["layer"] = layerJson(engine, *engine.layers().find(id));
    return ToolResult::ok(std::move(out), fmt::format("'{}' {}", layer.at("name").get<std::string>(), there == nullptr ? "made" : "set"));
}

// The fields both kinds have.
json common() {
    return {{"name", schema::string("Its name: a new name makes a new one, a name made before changes it")},
            {"id", schema::integer("Instead of the name: any layer of overlay.list, the person's too when they ask for it", 1)},
            {"position", pair("[x, y] in the picture, 0 to 1, from the bottom left; [0.5, 0.5] is the middle")},
            {"anchor", pair("Which point of the layer sits at the position: [0, 0] its bottom left, [0.5, 0.5] its middle, [1, 1] its top right")},
            {"scale", pair("[x, y] times its size")},
            {"rotation", schema::number("Degrees, counter-clockwise", -3600.0, 3600.0)},
            {"color", colour("[r, g, b] or [r, g, b, a], 0 to 1, as on screen")},
            {"opacity", schema::number("0 to 1", 0.0, 1.0)},
            {"glowColor", colour("The glow's colour")},
            {"blend", schema::string("How it mixes with the picture", {"normal", "add", "screen", "multiply"})},
            {"start", schema::number("Shown from this second of the timeline", 0.0)},
            {"end", schema::number("Shown until this second (0: to the end)", 0.0)},
            {"enabled", schema::boolean("False hides it")},
            {"order", schema::string("Bring it in front of the other layers, or put it behind them", {"top", "bottom"})},
            {"dryRun", schema::boolean("Check only; change nothing")}};
}

json putOutput() {
    return schema::object({{"id", schema::integer("The layer's id: its parameters are layers/<id>/...")},
                           {"name", schema::string("Its name")},
                           {"created", schema::boolean("It was not there before")},
                           {"changed", schema::boolean("The project was changed")},
                           {"dryRun", schema::boolean("Nothing was changed")},
                           {"layer", anything("The layer as overlay.list gives it")},
                           {"warnings", schema::array(schema::string("in words"), "What may not do what you expect")}},
                          {"id", "name", "created", "changed", "dryRun", "warnings"}, true);
}

} // namespace

void registerOverlayTools(ai::ToolRegistry& registry) {
    // ---- overlay.text -------------------------------------------------------------------------------------------------
    {
        ai::Tool tool;
        tool.definition.name = "overlay.text";
        tool.definition.title = "Put words over the picture";
        tool.definition.description =
            "Put words over the finished picture (an artist's name, a title, a wordmark), or change some already there: give its name and only "
            "the fields that change. It draws over any scene, in Perform, on the projection and in renders. Sizes are fractions of the "
            "picture's height, so it looks the same at any resolution. Every value is a parameter, layers/<id>/<field>, given in the answer: a "
            "route, a MIDI mapping, a timeline key or a look picker moves it, so it can pulse with the bass or fade. A font that is not "
            "installed is refused, with the nearest names. Words that sequence.add_overlay made belong to the sequence: document.patch "
            "{document: project} changes those, under /sequence/overlays, not this. One undo step. `dryRun` changes nothing.";
        json properties = common();
        properties.update(json{
            {"text", schema::string("The words; a line break starts a new line")},
            {"font", schema::string("An installed font: a family (\"Futura\") or an exact face (\"Futura-Bold\"); or \"System\", the Mac's own (San Francisco), in every weight")},
            {"weight", schema::number("-1 thin, 0 regular, 0.4 bold, 0.56 heavy, 0.62 to 1 black", -1.0, 1.0)},
            {"italic", schema::boolean("Slanted")},
            {"size", schema::number("Height of the letters' em, as a fraction of the picture's height (default 0.09)", 0.001, 4.0)},
            {"align", schema::string("How its lines line up", {"left", "center", "right"})},
            {"tracking", schema::number("Space added between letters, in em", -0.3, 2.0)},
            {"lineSpacing", schema::number("Times the font's own", 0.2, 4.0)},
            {"outlineWidth", schema::number("In em; 0 for none", 0.0, kSpread)},
            {"outlineColor", colour("The outline's colour")},
            {"glow", schema::number("How far it glows, in em; 0 for none", 0.0, kSpread)},
            {"shadowOpacity", schema::number("0 for no shadow", 0.0, 1.0)},
            {"shadowOffset", pair("[x, y] in em, up positive")}});
        tool.definition.inputSchema = schema::object(std::move(properties));
        tool.definition.outputSchema = putOutput();
        tool.definition.annotations = editAnnotations();
        tool.definition.since = kApiLevel;
        tool.execute = [](const json& args, ai::ToolContext& ctx) { return put(args, ctx, "text"); };
        registry.add(std::move(tool));
    }

    // ---- overlay.shape -----------------------------------------------------------------------------------------------
    {
        ai::Tool tool;
        tool.definition.name = "overlay.shape";
        tool.definition.title = "Put a shape over the picture";
        tool.definition.description =
            "Put a rectangle, an ellipse or a line over the finished picture, to go with words: a frame (a rectangle whose `color` has "
            "alpha 0, with a stroke), a rule under a title, a plate behind it (order \"bottom\"). Brackets are three thin lines each. Works as "
            "overlay.text does: a new name makes one, a name made before changes it, and its values are parameters. One undo step.";
        json properties = common();
        properties.update(json{{"shape", schema::string("What it is", {"rectangle", "ellipse", "line"})},
                               {"size", pair("[width, height] as fractions of the picture's height; a 16:9 picture is 1.78 wide")},
                               {"cornerRadius", schema::number("As a fraction of the picture's height", 0.0, 4.0)},
                               {"strokeWidth", schema::number("As a fraction of the picture's height; 0 for no stroke", 0.0, 1.0)},
                               {"strokeColor", colour("The stroke's colour")},
                               {"glow", schema::number("How far it glows, as a fraction of the picture's height", 0.0, 1.0)}});
        tool.definition.inputSchema = schema::object(std::move(properties));
        tool.definition.outputSchema = putOutput();
        tool.definition.annotations = editAnnotations();
        tool.definition.since = kApiLevel;
        tool.execute = [](const json& args, ai::ToolContext& ctx) { return put(args, ctx, "shape"); };
        registry.add(std::move(tool));
    }

    // ---- overlay.picture ---------------------------------------------------------------------------------------------
    {
        ai::Tool tool;
        tool.definition.name = "overlay.picture";
        tool.definition.title = "Put a logo or picture file over the picture";
        tool.definition.description =
            "Put a PNG with transparency (or a JPEG) over the finished picture: a logo, a wordmark, a badge. Its colours reach the screen as they "
            "are in the file. `size` is its height as a fraction of the picture's; its width follows the file's shape. `file` is one of the "
            "project's own files, by path or asset://project/ id: asset.import brings one in. `color` tints it, white leaving it alone. Works as overlay.text does: a "
            "new name makes one, a name made before changes it, its values are parameters, and a shader of the stage over can redraw it. "
            "One undo step.";
        json properties = common();
        properties.erase("glowColor");
        properties.update(json{{"file", schema::string("The PNG or JPEG, in the project")},
                               {"size", schema::number("Its height as a fraction of the picture's height (default 0.3)", 0.0, 8.0)}});
        tool.definition.inputSchema = schema::object(std::move(properties));
        tool.definition.outputSchema = putOutput();
        tool.definition.annotations = editAnnotations();
        tool.definition.since = kApiLevel;
        tool.execute = [](const json& args, ai::ToolContext& ctx) { return put(args, ctx, "picture"); };
        registry.add(std::move(tool));
    }

    // ---- overlay.list ------------------------------------------------------------------------------------------------
    {
        ai::Tool tool;
        tool.definition.name = "overlay.list";
        tool.definition.title = "List the words, shapes and pictures";
        tool.definition.description =
            "The words, shapes and picture files over the picture, from the back to the front: each one's id, name, values, the parameter that drives each, "
            "whether it shows now, and `owner`: assistant (made with these tools), person (made in the app: leave it alone unless they ask) or "
            "sequence (made by an overlay of the sequence, changed there). `box` is where it is now, {left, top, right, bottom} from 0 to 1 "
            "with 0, 0 at the top left, as a shader's `uv`, for a picture of the project's shape: aim a shader layer with it. `font` says which face is really drawn; `substituted` means the "
            "one asked for is not on this machine. A picture file has its size in `pixels`, or a `problem` when it cannot be drawn. `fonts` looks for installed fonts by part of a name.";
        tool.definition.inputSchema = schema::object({{"fonts", schema::string("Part of a font's name")}});
        tool.definition.outputSchema = schema::object(
            {{"layers", schema::array(anything("{id, name, kind, owner, showing, box, parameters, font?: {asked, drawn, substituted}, pixels?, notes?, problem?, and its values}"), "Back to front")},
             {"fonts", schema::array(schema::string("family"), "Installed families with that in their name, at most 60")}},
            {"layers"}, true);
        ai::ToolAnnotations a;
        a.readOnly = true;
        a.idempotent = true;
        a.requiresMainThread = true;
        tool.definition.annotations = ai::withLive(a, ai::LiveShow::Safe);
        tool.definition.since = kApiLevel;
        tool.execute = [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            json layers = json::array();
            static_cast<void>(engine.layers().build(engine.layers().reference, engine.timelineClock().seconds)); // measures the words
            for (const auto& layer : engine.layers().layers()) {
                layers.push_back(layerJson(engine, *layer));
            }
            const std::size_t n = layers.size();
            json out{{"layers", std::move(layers)}};
            if (args.contains("fonts")) {
                const std::string part = folded(args.at("fonts").get<std::string>());
                json fonts = json::array();
                for (const std::string& family : comp::fontBackend().families()) {
                    if (fonts.size() < 60 && folded(family).find(part) != std::string::npos) {
                        fonts.push_back(family);
                    }
                }
                out["fonts"] = std::move(fonts);
            }
            return ToolResult::ok(std::move(out), fmt::format("{} layer(s)", n));
        };
        registry.add(std::move(tool));
    }

    // ---- overlay.remove ----------------------------------------------------------------------------------------------
    {
        ai::Tool tool;
        tool.definition.name = "overlay.remove";
        tool.definition.title = "Remove words, a shape or a picture";
        tool.definition.description =
            "Take words, a shape or a picture file out of the picture, by its name if it was made with these tools, or by its id. What moved its parameters has "
            "nothing to move until an undo brings it back. One undo step.";
        tool.definition.inputSchema =
            schema::object({{"name", schema::string("Its name, for one made with these tools")}, {"id", schema::integer("Any layer of overlay.list", 1)}});
        tool.definition.outputSchema = schema::object({{"id", schema::integer("The layer that was removed")},
                                                       {"name", schema::string("Its name")},
                                                       {"changed", schema::boolean("The project was changed")}},
                                                      {"id", "name", "changed"}, true);
        tool.definition.annotations = editAnnotations();
        tool.definition.annotations.destructive = true;
        tool.definition.since = kApiLevel;
        tool.execute = [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const comp::Layer* layer = find(engine, args);
            if (layer == nullptr) {
                return refuse(ToolErrorCode::NotFound, "no such layer", "overlay.list gives the names and ids; one the person made goes by its id");
            }
            if (seq::CompositionLayerSink::ownedName(layer->name)) {
                return sequences(*layer);
            }
            const std::uint32_t id = layer->id;
            const std::string name = layer->name;
            json block = currentBlock(engine);
            json& layers = block["layers"];
            layers.erase(std::remove_if(layers.begin(), layers.end(), [&](const json& l) { return l.value("id", 0u) == id; }), layers.end());
            if (ToolResult applied = install(ctx, block, name, "removed"); !applied.success) {
                return applied;
            }
            return ToolResult::ok(json{{"id", id}, {"name", name}, {"changed", true}}, fmt::format("removed '{}'", name));
        };
        registry.add(std::move(tool));
    }
}

} // namespace avgen::api
