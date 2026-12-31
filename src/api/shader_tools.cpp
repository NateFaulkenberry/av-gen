// The shader-layer tools (ADR-3186): an agent writes its own shader for a look the engine's parameters cannot make.
//
//   shader.check   the source, checked: the static guard at once (header and limits, every loop bounded; refused with
//                  the author's line numbers and nothing queued), then a GPU job that compiles it, draws it alone
//                  off-screen at a tiny size first and times it, then captures a preview frame of the project with the
//                  layer in place. Nothing in the project changes (ADR-3187, ADR-3188).
//   shader.add     a passed check's source, written into the project (shaders/<name>.wgsl, a new file for each
//                  version, never over another) and added -- or put in place of the layer of that name. One undo step.
//   shader.set     enabled, stage and position of a layer.
//   shader.remove  a layer out of the project (its file stays, so an undo brings it back).
//   shader.list    the layers, their inputs and the parameter paths that drive them.
//
// A layer's inputs are parameters (shader/<name>/<input>): parameter.set, modulation.create and the timeline drive
// them, so the controls need no tool of their own. Every edit goes through the "shaders" project block
// (app/engine_shader_block.cpp), which the transaction snapshot and Studio's edit history restore.

#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "api/answer_parts.hpp"
#include "api/jobs.hpp"
#include "api/open_for_write.hpp"
#include "api/path_policy.hpp"
#include "api/schema_types.hpp"
#include "api/session.hpp"
#include "api/version.hpp"
#include "app/engine.hpp"
#include "core/hash.hpp"
#include "scene/composition.hpp"
#include "shaders/shader_layers.hpp"
#include "shaders/shader_safety.hpp"
#include "shaders/surface_shader.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <utility>

namespace avgen::api {

using nlohmann::json;
namespace schema = ai::schema;
namespace fs = std::filesystem;
using ai::ToolErrorCode;
using ai::ToolResult;

namespace {

std::atomic<std::uint64_t> gCheckSerial{1};

constexpr const char* kCheckTool = "shader.check";
constexpr std::size_t kMaxNameLength = 48;

json anything(std::string description) { return json{{"description", std::move(description)}}; }

ToolResult refuse(ToolErrorCode code, std::string message, std::string recovery, json details = nullptr) {
    return ToolResult::failure(code, std::move(message), std::move(recovery), std::move(details));
}

bool validName(const std::string& name) {
    if (name.empty() || name.size() > kMaxNameLength) {
        return false;
    }
    if (!(std::isalpha(static_cast<unsigned char>(name[0])) != 0)) {
        return false;
    }
    return std::all_of(name.begin(), name.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; });
}

std::optional<ToolResult> checkName(const std::string& name) {
    if (!validName(name)) {
        return refuse(ToolErrorCode::InvalidArguments,
                      fmt::format("'{}' is not a layer name: letters, digits and _, starting with a letter, at most {}", name,
                                  kMaxNameLength),
                      "e.g. \"watercolour\" or \"beat_glow\"; the name is the file's and the parameters' (shader/<name>/...)",
                      json{{"field", "name"}});
    }
    return std::nullopt;
}

json diagnosticsJson(const std::vector<shaders::ShaderDiagnostic>& diagnostics) {
    json out = json::array();
    for (const auto& d : diagnostics) {
        out.push_back(d.toJson());
    }
    return out;
}

const char* inputTypeLabel(shaders::InputType t) { return shaders::inputTypeName(t); }

// The inputs of a parsed layer as an agent sets them: name, type, the parameter path, default and range.
json inputsJson(const std::string& layer, const shaders::ShaderDescription& d) {
    json out = json::array();
    for (const auto& in : d.inputs) {
        json j{{"name", in.name}, {"type", inputTypeLabel(in.type)}, {"parameter", "shader/" + layer + "/" + in.name}};
        j["default"] = in.defaultValue.size() == 1 ? json(in.defaultValue[0]) : json(in.defaultValue);
        if (!in.minValue.empty()) {
            j["min"] = in.minValue.size() == 1 ? json(in.minValue[0]) : json(in.minValue);
        }
        if (!in.maxValue.empty()) {
            j["max"] = in.maxValue.size() == 1 ? json(in.maxValue[0]) : json(in.maxValue);
        }
        if (!in.label.empty() && in.label != in.name) {
            j["label"] = in.label;
        }
        for (const params::ParamChoice& c : in.choices) {
            j["choices"].push_back({{"value", c.value}, {"name", c.name}});
        }
        out.push_back(std::move(j));
    }
    return out;
}

// `inputs` {name: number | bool | [numbers]} checked against the layer's INPUTS. Returns the values as arrays.
std::optional<ToolResult> readInputValues(const json& given, const shaders::ShaderDescription& d, json& out) {
    out = json::object();
    if (given.is_null()) {
        return std::nullopt;
    }
    if (!given.is_object()) {
        return refuse(ToolErrorCode::InvalidArguments, "inputs must be an object of input name to value",
                      "e.g. {\"strength\": 0.6, \"tint\": [1, 0.4, 0.2, 1]}", json{{"field", "inputs"}});
    }
    for (const auto& [key, value] : given.items()) {
        const auto it = std::find_if(d.inputs.begin(), d.inputs.end(), [&](const auto& in) { return in.name == key; });
        if (it == d.inputs.end()) {
            std::string names;
            for (const auto& in : d.inputs) {
                names += (names.empty() ? "" : ", ") + in.name;
            }
            return refuse(ToolErrorCode::InvalidArguments, fmt::format("the layer has no input '{}'", key),
                          names.empty() ? std::string("this layer declares no INPUTS") : "its inputs: " + names,
                          json{{"field", "inputs." + key}});
        }
        json v = value.is_array() ? value : json::array({value});
        json numbers = json::array();
        for (const json& c : v) {
            if (c.is_boolean()) {
                numbers.push_back(c.get<bool>() ? 1.0 : 0.0);
            } else if (c.is_number()) {
                numbers.push_back(c.get<double>());
            } else {
                return refuse(ToolErrorCode::InvalidArguments, fmt::format("input '{}' takes numbers", key),
                              "a number, true/false, or an array of numbers (a colour is [r, g, b, a])",
                              json{{"field", "inputs." + key}});
            }
        }
        if (numbers.size() != it->componentCount()) {
            return refuse(ToolErrorCode::InvalidArguments,
                          fmt::format("input '{}' is a {} and takes {} number(s), not {}", key, inputTypeLabel(it->type),
                                      it->componentCount(), numbers.size()),
                          "give one value per component", json{{"field", "inputs." + key}});
        }
        out[key] = std::move(numbers);
    }
    return std::nullopt;
}

std::string readFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// The project's folder, canonical, or empty when none is open.
fs::path projectFolder(ai::ToolContext& ctx) {
    const fs::path folder = ctx.paths().projectFolder();
    if (folder.empty()) {
        return {};
    }
    std::error_code ec;
    const fs::path canonical = fs::weakly_canonical(folder, ec);
    return ec ? folder : canonical;
}

bool inside(const fs::path& root, const fs::path& p) {
    const fs::path rel = p.lexically_normal().lexically_relative(root.lexically_normal());
    return !rel.empty() && *rel.begin() != ".." && !rel.is_absolute();
}

// The layers as the block lists them (an array, possibly empty).
json currentBlock(app::Engine& engine) {
    json block = engine.projectBlock("shaders");
    return block.is_array() ? block : json::array();
}

std::ptrdiff_t indexOf(const json& block, const std::string& name) {
    for (std::size_t i = 0; i < block.size(); ++i) {
        if (block[i].value("name", std::string{}) == name) {
            return static_cast<std::ptrdiff_t>(i);
        }
    }
    return -1;
}

json layerNames(app::Engine& engine) {
    json out = json::array();
    for (const auto& l : engine.shaderLayers().layers()) {
        out.push_back(l->name);
    }
    return out;
}

ToolResult applyBlock(ai::ToolContext& ctx, const json& block) {
    if (auto r = ctx.engine().applyProjectBlocks({{"shaders", block.empty() ? json() : block}}); !r) {
        return refuse(ToolErrorCode::InvalidArguments, r.error().message, "nothing was changed");
    }
    return ToolResult::ok(json::object());
}

ai::ToolAnnotations editAnnotations(const char* why) {
    ai::ToolAnnotations a;
    a.mutatesProject = true;
    a.undoable = true;
    a.requiresMainThread = true;
    a.permissions = {"read"};
    a.executionClass = ai::ExecutionClass::Structural;
    return ai::withLive(a, ai::LiveShow::Never, why);
}

constexpr const char* kContract =
    "A shader layer is WGSL: an optional JSON header in a block comment, /*{ \"INPUTS\": [...], \"PASSES\": [...] }*/, "
    "then a body that defines fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> (uv 0..1 from the top "
    "left; return linear HDR colour). The engine declares the rest: sys.time, sys.timeDelta, sys.frameIndex, "
    "sys.passIndex, sys.renderSize, sys.passSize; sys.audio (rms, bass, mid, treble), sys.audio2 (lowMid, highMid, "
    "onset, beatPhase), sys.beat (bpm, beatCount, barPhase, progress); inputs.<name> for each INPUT; linearSampler; "
    "inputImage (a post or late layer: the scene before tone mapping; a background layer: black); audioSpectrum "
    "(binCount x 1, r = log magnitude 0..1); audioWaveform (2048 x 1, the sound itself, about the last 43 ms, oldest "
    "first, -1..1: r = left, g = right, b = their mean; it starts on a rising zero crossing, so a drawn line stands "
    "still; 0 in silence); and each named pass target as a texture by its TARGET name (a PERSISTENT "
    "one holds the previous frame, for feedback). Every layer also has a fade, the parameter shader/<layer>/opacity (0 to 1, "
    "at first 1; layerOpacity if you declare an input called opacity): the engine applies it, so do not write one. "
    "INPUT types: float, long, bool, color, point2D, event, each with "
    "NAME, TYPE, DEFAULT and for numbers MIN and MAX; each becomes the parameter shader/<layer>/<input>. Limits: no "
    "loop or while; a for loop must count a var from a number to a number (or a const) by a fixed step, at most 256 "
    "times, and nested loops multiply (at most 4096 loop trips per pixel); at most 4 passes, no pass target larger "
    "than the frame, at most 2 FLOAT targets, at most 32 inputs, 64 KB of source; declare no @group or @binding. "
    "Scene depth: \"DEPTH\": true in the header of a post or late layer (not a background one, which draws before the "
    "scene) adds sceneDistance(uv) (metres from the camera), scenePosition(uv) (world position), sceneRay(uv) (world "
    "direction), sceneIsSky(uv) (nothing solid there; the distance is then 1e7), sceneProject(world) (xy = uv, z = "
    "distance, negative behind the camera), sceneHidden(world, margin) (1 when something solid stands more than margin "
    "metres in front of a world position, 0 when it can be seen or is outside the picture) and sceneCamera.position. "
    "Only solid surfaces are in the depth: see-through surfaces, water, most particles, ribbons, clouds and fog are not, "
    "and a pixel of one has the distance of what is behind it (for water, the bed). Reads take the nearest pixel, never "
    "an average, so an edge has no false distances; do not blur or average distances yourself.";

// ADR-3330: a background layer draws before the scene, so there is no depth for it to read.
std::optional<ToolResult> refuseBackgroundDepth(const std::string& name, shaders::LayerStage stage, const shaders::ShaderDescription& d) {
    if (stage != shaders::LayerStage::Background || !d.depth) {
        return std::nullopt;
    }
    return refuse(ToolErrorCode::InvalidArguments,
                  fmt::format("'{}' reads the scene's depth (\"DEPTH\": true), and a background layer draws before the scene", name),
                  "use the stage post or late (sceneIsSky(uv) finds the pixels a background layer would draw), or take DEPTH "
                  "out of the header",
                  json{{"field", "stage"}});
}

constexpr const char* kOverContract =
    " AN EFFECT ON WORDS or on a shape: a layer that declares one input {\"NAME\": \"words\", \"TYPE\": \"image\"} has the stage over "
    "and redraws one layer of overlay.list, which `images` names: {\"words\": \"title\"}. The texture `words` holds that layer "
    "alone over the whole frame, sharp at the output's size, in display colours (0 to 1, not linear, no bloom) multiplied by "
    "their alpha, and 0 where it is empty; mainImage returns the same kind of value, drawn where the layer was in place of it. "
    "Move, repeat or cut it by reading at another uv; scale all four numbers to fade a part; add rgb with little alpha for a glow. "
    "Its opacity means how much of the effect: at 0 the layer shows as it is, at 1 the effect alone. Several on one layer apply in "
    "order, each to what the one before made. DEPTH and the other stages do not go with it.";

constexpr const char* kSurfaceContract =
    " A SURFACE SHADER draws a model's surface instead of the picture: use it when the look belongs on the model itself "
    "(skin that ripples, facets that shift colour, glowing veins). Its body defines fn surface(p: SurfacePoint, base: "
    "Surface) -> Surface in place of mainImage, its stage is surface, and `node` names the model. `base` is the model's "
    "own material at that point with its textures applied: change what you want and return it; the engine then lights it, "
    "with shadows, reflections, fog and bloom as for any material. Surface has color, roughness, metallic, emission, "
    "opacity, occlusion and normal (world space). SurfacePoint has position (world, metres), local (the model's own "
    "space: stays with it as it moves), normal, view (towards the camera), uv, distance and pixel (metres of surface "
    "under one pixel: fade detail finer than about two of them, or it shimmers). For a ripple or relief, work out a "
    "height h in metres and its slope, and return s.normal = surfaceBump(s.normal, gradient) with the gradient in world "
    "space, or surfaceBumpLocal(s.normal, gradient) when h is a function of p.local. sys and inputs are as in a layer; "
    "there are no textures to read, no PASSES, no DEPTH, no discard and no dpdx/fwidth. What it cannot do: the outline "
    "does not move (relief looks right up to about 1% of the model's size); animated characters, scattered copies and "
    "shapes made from primitives are refused for now; and a path-traced render draws the model's own material (its result names those models in trace.drawnPlain). At most 8 "
    "switched on in a scene.";

struct SurfaceTarget {
    std::string node;
    std::string material;
};

std::string listed(const std::vector<std::string>& names) {
    std::string out;
    for (const std::string& n : names) {
        out += (out.empty() ? "'" : ", '") + n + "'";
    }
    return out;
}

// ADR-3345: the model a surface shader is for, or why it cannot be on it.
std::optional<ToolResult> readSurfaceTarget(app::Engine& engine, const SurfaceTarget& t) {
    scene::Composition* comp = engine.composition();
    if (comp == nullptr) {
        return refuse(ToolErrorCode::FailedPrecondition, "this session has no scene with a model to put a surface shader on",
                      "create or open a project with a scene");
    }
    std::vector<std::string> models;
    for (const auto& n : comp->nodes()) {
        if (n && n->kind == scene::NodeKind::Gltf) {
            models.push_back(n->name);
        }
    }
    const std::string which = models.empty() ? std::string("the scene has no model yet: add one, then name its node")
                                             : "the models here: " + listed(models);
    if (t.node.empty()) {
        return refuse(ToolErrorCode::InvalidArguments, "a surface shader needs `node`, the model it draws", which, json{{"field", "node"}});
    }
    const scene::CompositionNode* node = std::as_const(*comp).findNode(t.node);
    if (node == nullptr) {
        return refuse(ToolErrorCode::NotFound, fmt::format("no node named '{}'", t.node), which, json{{"field", "node"}});
    }
    if (node->kind != scene::NodeKind::Gltf) {
        return refuse(ToolErrorCode::InvalidArguments,
                      fmt::format("'{}' is a {} node; a surface shader goes on a node made from a model file", t.node,
                                  scene::nodeKindName(node->kind)),
                      which, json{{"field", "node"}});
    }
    const scene::Composition::SurfaceParts parts = comp->surfaceParts(t.node);
    if (parts.still == 0) {
        return refuse(ToolErrorCode::InvalidArguments,
                      parts.skinned > 0 ? fmt::format("'{}' is an animated character; a surface shader does not reach a skinned model yet", t.node)
                                        : fmt::format("'{}' draws no model parts now (hidden, or its file did not load)", t.node),
                      which, json{{"field", "node"}});
    }
    if (!t.material.empty() && std::ranges::find(parts.materials, t.material) == parts.materials.end()) {
        return refuse(ToolErrorCode::InvalidArguments, fmt::format("'{}' has no material '{}'", t.node, t.material),
                      parts.materials.empty() ? std::string("the model names no materials: leave `material` out to draw all of it")
                                              : "its materials: " + listed(parts.materials) + " (leave it out for all of them)",
                      json{{"field", "material"}});
    }
    return std::nullopt;
}

// ADR-3394: `images` {input: composition layer} of a layer that reads one. `source` gets the layer's id.
std::optional<ToolResult> readImage(const app::Engine& engine, const json& given, const std::string& input, std::uint32_t& source) {
    std::string layers;
    for (const auto& l : engine.layers().layers()) {
        layers += fmt::format("{}'{}' (id {})", layers.empty() ? "" : ", ", l->name, l->id);
    }
    layers = layers.empty() ? std::string("there are none yet: overlay.text makes one") : "the layers over the picture: " + layers;
    if (!given.is_object() || !given.contains(input) || given.size() != 1) {
        return refuse(ToolErrorCode::InvalidArguments, fmt::format("the shader reads the image '{}': say which layer that is, and no other", input),
                      fmt::format("images: {{\"{}\": \"a layer's name\"}}; {}", input, layers), json{{"field", "images"}});
    }
    const json& wanted = given.at(input);
    std::vector<std::uint32_t> found;
    for (const auto& l : engine.layers().layers()) {
        if (wanted.is_string() ? l->name == wanted.get<std::string>() : wanted.is_number_unsigned() && l->id == wanted.get<std::uint32_t>()) {
            found.push_back(l->id);
        }
    }
    if (found.size() != 1) {
        return refuse(found.empty() ? ToolErrorCode::NotFound : ToolErrorCode::Conflict,
                      fmt::format("{} layer over the picture is {}", found.empty() ? "no" : "more than one", wanted.dump()),
                      (found.empty() ? "" : "give its id; ") + layers, json{{"field", "images." + input}});
    }
    source = found.front();
    return std::nullopt;
}

// The renderer draws the first eight and leaves any after them plain, so the ninth is refused where it is switched on.
std::optional<ToolResult> refuseNinthSurface(const app::Engine& engine, const std::string& name) {
    std::vector<std::string> on;
    for (const auto& l : engine.shaderLayers().layers()) {
        if (l->stage == shaders::LayerStage::Surface && l->enabled && l->name != name) {
            on.push_back(l->name);
        }
    }
    if (on.size() < shaders::kMaxSurfaceShaders) {
        return std::nullopt;
    }
    return refuse(ToolErrorCode::FailedPrecondition,
                  fmt::format("the scene has {} surface shaders switched on, and that is the most it may have", on.size()),
                  "remove one or switch it off with shader.set: " + listed(on), json{{"field", "name"}});
}

} // namespace

void registerShaderTools(ai::ToolRegistry& registry) {
    // ---- shader.check ---------------------------------------------------------------------------------------------
    {
        ai::Tool tool;
        tool.definition.name = kCheckTool;
        tool.definition.title = "Check a shader layer";
        tool.definition.description =
            std::string("Check a shader layer you wrote before it joins the project, and see it. Use a shader layer for a "
                        "look the engine's own settings cannot make (look/*, post/*, grade/*, the environment): a painterly "
                        "or watercolour treatment, a glow pattern of your own, an effect driven by the music. `source` is "
                        "the whole WGSL file; `name` names the layer, its file and its parameters; `stage` is post (the "
                        "default: over the scene before tone mapping), late (after the trails and temporal effects) or "
                        "background (behind the scene, drawn where nothing else is). The static checks run at once: a "
                        "header or limit problem is refused with the line in your source and nothing else happens. Then "
                        "it returns a job: job.wait for it. The job compiles the layer on the GPU (a compile error comes "
                        "back in result.shaderCheck.diagnostics with the line and column in YOUR source), draws it alone "
                        "to time it (refused over about 25 ms a frame at 1920x1080), then renders a preview frame of the "
                        "project with the layer in place, to `outputs[0].path`: read the image to judge it. If a layer "
                        "of this name is already in the project, the preview shows this source in its place. `inputs` "
                        "sets input values for the preview (and for shader.add). Nothing in the project changes; to add "
                        "the layer, call shader.add with this job's id. ") +
            kContract + kOverContract + kSurfaceContract;
        tool.definition.inputSchema = schema::object(
            {{"name", schema::string("The layer's name: letters, digits and _, starting with a letter (at most 48)")},
             {"source", schema::string("The whole WGSL file: the optional /*{...}*/ header, then the body with mainImage")},
             {"stage", schema::string("post (default), late or background; surface for a source that defines fn surface "
                                      "(the default for one)",
                                      {"post", "late", "background", "surface", "over"})},
             {"images", anything("A shader with an input of TYPE image: {that input: the name or id of the layer it reads, from overlay.list}")},
             {"node", schema::string("A surface shader's model: the node's name")},
             {"material", schema::string("The one material of that model it draws, by name (left out: all of it)")},
             {"inputs", anything("Input values for the preview, by input name: a number, true/false or an array")},
             {"time", schema::number("The preview frame's time in seconds (default: the playhead). More than 60 seconds in, only the last 60 are played before it, so its particles are not the exact ones", 0.0)},
             {"width", schema::integer("The preview's width in pixels (default 640; the height follows the project)", 64, 1920)},
             {"tier", schema::string("The preview's quality tier (default realtime)", {"preview", "realtime", "high", "offline"})}},
            {"name", "source"});
        tool.definition.outputSchema = schema::object(
            {{"job", schema::string("The check's job id: job.wait for it, then pass it to shader.add")},
             {"name", schema::string("The layer")},
             {"stage", schema::string("Its stage")},
             {"replaces", schema::boolean("A layer of this name is in the project and the check is for its replacement")},
             {"inputs", schema::array(anything("{name, type, parameter, default, min?, max?, choices?: [{value, name}]}"), "The layer's inputs")},
             {"workPerPixel", schema::integer("Loop trips per pixel, as the static check counts them")},
             {"depth", schema::boolean("It reads the scene's depth; result.shaderCheck.estimatedDepthMsAt1080p is then roughly "
                                       "what those reads cost")},
             {"path", schema::string("Where the preview frame will be written")}},
            {"job", "name", "stage", "replaces", "inputs", "path"}, true);
        ai::ToolAnnotations a;
        a.mutatesSession = true; // a job record and a preview file
        a.expensive = true;
        a.supportsCancellation = true;
        a.supportsProgress = true;
        a.executionClass = ai::ExecutionClass::Job;
        a.permissions = {"gpu", "write"};
        a.requirements = {"composition"};
        tool.definition.annotations = ai::withLive(a, ai::LiveShow::Never, ai::kLiveWhyJob);
        tool.definition.since = kApiLevel;
        tool.execute = [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            Session* session = ctx.session();
            if (session == nullptr) {
                return refuse(ToolErrorCode::FailedPrecondition, "shader.check runs inside a session, and this call has none",
                              "call it through api::Session::call");
            }
            app::Engine& engine = ctx.engine();
            const std::string name = args.value("name", std::string{});
            if (auto bad = checkName(name)) {
                return *bad;
            }
            const std::string source = args.value("source", std::string{});
            const shaders::SafetyReport report = shaders::checkShaderSafety(source, name);
            const bool surface = report.parsed && report.parsed->description.surface;
            const std::string image = report.parsed ? report.parsed->description.image : std::string{};
            const std::string stageName = args.value("stage", std::string(surface ? "surface" : !image.empty() ? "over" : "post"));
            auto stage = shaders::layerStageFromName(stageName);
            if (!stage) {
                return refuse(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a stage", stageName),
                              "post, late, background, surface or over", json{{"field", "stage"}});
            }
            if (!report.ok) {
                return refuse(ToolErrorCode::InvalidArguments,
                              fmt::format("the shader is refused before the GPU sees it: {}", report.firstError()),
                              "fix the lines error.details.diagnostics names (line numbers are your source's) and check again",
                              json{{"field", "source"}, {"diagnostics", diagnosticsJson(report.diagnostics)}});
            }
            if (surface != (*stage == shaders::LayerStage::Surface)) {
                return refuse(ToolErrorCode::InvalidArguments,
                              surface ? "the source defines fn surface, which draws a model's surface, and the stage is a picture's"
                                      : "a surface shader defines fn surface(p: SurfacePoint, base: Surface) -> Surface, and this source defines mainImage",
                              surface ? "use the stage surface and name the model in `node`" : "define surface, or use the stage post, late or background",
                              json{{"field", "stage"}});
            }
            if (image.empty() == (*stage == shaders::LayerStage::Over)) {
                return refuse(ToolErrorCode::InvalidArguments,
                              image.empty() ? std::string("the stage over redraws a layer over the picture, and this source declares no input of TYPE image")
                                            : fmt::format("the source reads the image '{}', a layer over the picture, and the stage is the scene's", image),
                              image.empty() ? "declare one, or use the stage post, late or background" : "use the stage over (or leave it out)",
                              json{{"field", "stage"}});
            }
            std::uint32_t on = 0;
            if (!image.empty()) {
                if (auto bad = readImage(engine, args.value("images", json()), image, on)) {
                    return *bad;
                }
            } else if (args.contains("images")) {
                return refuse(ToolErrorCode::InvalidArguments, "`images` is for a shader with an input of TYPE image, and this one has none",
                              "leave it out, or declare the input", json{{"field", "images"}});
            }
            const SurfaceTarget target{args.value("node", std::string{}), args.value("material", std::string{})};
            if (surface) {
                if (auto bad = readSurfaceTarget(engine, target)) {
                    return *bad;
                }
                if (auto bad = refuseNinthSurface(engine, name)) { // its preview would show the model plain
                    return *bad;
                }
            } else if (!target.node.empty() || !target.material.empty()) {
                return refuse(ToolErrorCode::InvalidArguments, "`node` and `material` are for a surface shader, and this one draws over the picture",
                              "leave them out, or define fn surface", json{{"field", "node"}});
            }
            if (auto bad = refuseBackgroundDepth(name, *stage, report.parsed->description)) {
                return *bad;
            }
            json values;
            if (auto bad = readInputValues(args.value("inputs", json()), report.parsed->description, values)) {
                return *bad;
            }
            const fs::path folder = projectFolder(ctx);
            if (folder.empty()) {
                return refuse(ToolErrorCode::FailedPrecondition, "a shader layer joins the open project, and none is open",
                              "project.create or project.open first");
            }
            auto scratch = session->scratchDir();
            if (!scratch) {
                return refuse(ToolErrorCode::Internal, scratch.error().message, "report this");
            }
            const std::uint64_t serial = gCheckSerial.fetch_add(1, std::memory_order_relaxed);
            const fs::path staged = *scratch / fmt::format("shader-check-{}", serial) / (name + ".wgsl");
            std::error_code ec;
            fs::create_directories(staged.parent_path(), ec);
            {
                std::ofstream out(staged, std::ios::binary);
                out << source;
                if (!out) {
                    return refuse(ToolErrorCode::Internal, "cannot stage the shader for its check", "report this");
                }
            }
            auto preview = ctx.paths().forWrite((folder / "renders" / "shader-checks" / fmt::format("{}-{}.png", name, serial)).string());
            if (!preview) {
                return ToolResult::failure(preview.error());
            }
            const bool replaces = engine.shaderLayers().findByName(name) != nullptr;

            RenderRequest request;
            request.capture = true;
            request.file = *preview;
            request.format = RenderFormat::Png;
            request.history = RenderHistory::Seek;
            request.shaderProbe = name;
            const double fps = engine.renderSettings().fps > 0.0 ? engine.renderSettings().fps : 30.0;
            const double t = args.contains("time") ? args.at("time").get<double>() : std::max(0.0, engine.positionSeconds());
            request.startSeconds = t;
            request.endSeconds = t + 1.0 / fps;
            request.replayWindowSeconds = previewReplayWindow(t, kPreviewReplaySeconds); // ADR-3352: hours in, too
            json renderArgs{{"width", args.value("width", 640)}, {"tier", args.value("tier", std::string("realtime"))}};
            // The project copy the job renders gets the candidate in place of the layer of that name, or at the end.
            const auto amend = [&](const fs::path& snapshot) -> Result<void> {
                std::ifstream in(snapshot);
                json doc = json::parse(in, nullptr, false);
                if (doc.is_discarded() || !doc.is_object()) {
                    return fail("the project copy is not JSON");
                }
                json entry{{"path", staged.string()}, {"stage", shaders::layerStageName(*stage)}, {"enabled", true}, {"name", name}};
                if (on != 0) {
                    entry["source"] = on;
                }
                if (surface) {
                    entry["node"] = target.node;
                    entry["material"] = target.material;
                }
                json shadersArr = doc.contains("shaders") && doc["shaders"].is_array() ? doc["shaders"] : json::array();
                bool placed = false;
                for (auto& e : shadersArr) {
                    const std::string en = e.contains("name") && e["name"].is_string()
                                               ? e["name"].get<std::string>()
                                               : shaders::ShaderLayerSet::defaultName(fs::path(e.value("path", std::string{})));
                    if (en == name) {
                        e = entry;
                        placed = true;
                    }
                }
                if (!placed) {
                    shadersArr.push_back(entry);
                }
                doc["shaders"] = shadersArr;
                for (const auto& [input, v] : values.items()) {
                    doc["parameters"]["shader/" + name + "/" + input] = v.size() == 1 ? v[0] : v;
                }
                std::ofstream out(snapshot, std::ios::binary | std::ios::trunc);
                out << doc.dump(2);
                return out ? Result<void>{} : fail("cannot write the project copy");
            };
            ToolResult submitted = submitRenderJob(renderArgs, ctx, kCheckTool, std::move(request), *preview, amend);
            if (!submitted.success) {
                return submitted;
            }
            const std::string id = submitted.value.value("job", std::string{});
            const auto sha = sha256File(staged);
            session->jobs().update(id, [&](JobRecord& r) {
                r.request["shader"] = json{{"name", name},
                                           {"stage", shaders::layerStageName(*stage)},
                                           {"source", staged.string()},
                                           {"sha256", sha ? json(*sha) : json(nullptr)},
                                           {"layer", on},
                                           {"node", target.node},
                                           {"material", target.material},
                                           {"inputs", values}};
            });
            json out{{"job", id},
                     {"name", name},
                     {"stage", shaders::layerStageName(*stage)},
                     {"replaces", replaces},
                     {"inputs", inputsJson(name, report.parsed->description)},
                     {"workPerPixel", report.workPerPixel},
                     {"depth", report.parsed->description.depth},
                     {"path", preview->string()}};
            return ToolResult::ok(std::move(out), fmt::format("{}: checking '{}' on the GPU; job.wait for the verdict and the preview", id, name));
        };
        registry.add(std::move(tool));
    }

    // ---- shader.add -----------------------------------------------------------------------------------------------
    {
        ai::Tool tool;
        tool.definition.name = "shader.add";
        tool.definition.title = "Add a checked shader layer";
        tool.definition.description =
            "Add the shader layer a passed shader.check job checked to the project: `check` is that job's id. The source "
            "is written into the project's shaders/ folder (a new file for each version; nothing is overwritten) and the "
            "layer drawn at the stage the check named, after the layers already there (shader.set moves it). If a layer "
            "of that name is already in the project, this one takes its place and its inputs that keep their name and "
            "type keep their values. The check's `inputs` are set. Each input is then the parameter "
            "shader/<name>/<input>: set it with parameter.set, drive it from the music with modulation.create or key it "
            "on the timeline. A check that failed, or has not finished, is refused. One undo step; it saves with the "
            "project. `dryRun` reports and changes nothing.";
        tool.definition.inputSchema = schema::object(
            {{"check", schema::string("The id of a shader.check job that passed")},
             {"dryRun", schema::boolean("Check only; write nothing and change nothing")}},
            {"check"});
        tool.definition.outputSchema = schema::object(
            {{"name", schema::string("The layer")},
             {"stage", schema::string("Its stage")},
             {"file", schema::string("Its source in the project, relative to the project folder")},
             {"replaced", schema::boolean("It took the place of a layer of the same name")},
             {"inputs", schema::array(anything("{name, type, parameter, default, min?, max?, choices?: [{value, name}]}"), "Its inputs")},
             {"layers", schema::array(schema::string("name"), "Every layer, in drawing order")},
             {"dryRun", schema::boolean("Nothing was changed")},
             {"changed", schema::boolean("The project was changed")}},
            {"name", "stage", "replaced", "inputs", "layers", "dryRun", "changed"}, true);
        tool.definition.annotations =
            editAnnotations("compiles a new pipeline for the layer and rebuilds the post chain, which stalls the live frame");
        tool.definition.since = kApiLevel;
        tool.execute = [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            Session* session = ctx.session();
            if (session == nullptr) {
                return refuse(ToolErrorCode::FailedPrecondition, "shader.add runs inside a session, and this call has none",
                              "call it through api::Session::call");
            }
            app::Engine& engine = ctx.engine();
            const bool dryRun = args.value("dryRun", false);
            const std::string id = args.value("check", std::string{});
            const auto record = session->jobs().get(id);
            if (!record || record->tool != kCheckTool || !record->request.contains("shader")) {
                return refuse(ToolErrorCode::NotFound, fmt::format("no shader.check job '{}' in this session", id),
                              "check the layer with shader.check, then pass its job id", json{{"field", "check"}});
            }
            if (record->state == JobState::Queued || record->state == JobState::Preparing || record->state == JobState::Running) {
                return refuse(ToolErrorCode::FailedPrecondition, fmt::format("the check {} has not finished", id),
                              "job.wait for it first", json{{"field", "check"}});
            }
            const json verdict = record->result.is_object() ? record->result.value("shaderCheck", json()) : json();
            if (record->state != JobState::Succeeded || !verdict.is_object() || !verdict.value("passed", false)) {
                const std::string why = record->error ? record->error->message
                                                      : (verdict.is_object() ? verdict.value("summary", std::string("it did not pass"))
                                                                             : std::string("it did not pass"));
                return refuse(ToolErrorCode::FailedPrecondition, fmt::format("the check {} did not pass: {}", id, why),
                              "fix the source (job.status shows result.shaderCheck.diagnostics) and check it again",
                              json{{"field", "check"}, {"diagnostics", verdict.is_object() ? verdict.value("diagnostics", json::array()) : json::array()}});
            }
            const json& shader = record->request.at("shader");
            const std::string name = shader.value("name", std::string{});
            const std::string stage = shader.value("stage", std::string("post"));
            const fs::path staged = shader.value("source", std::string{});
            const std::string source = readFile(staged);
            const auto sha = sha256File(staged);
            if (source.empty() || !sha || *sha != shader.value("sha256", std::string{})) {
                return refuse(ToolErrorCode::FailedPrecondition, "the checked source is gone or has changed since its check",
                              "check the layer again", json{{"field", "check"}});
            }
            const shaders::SafetyReport report = shaders::checkShaderSafety(source, name);
            if (!report.ok) { // the limits are the code's, and the code may be newer than the check
                return refuse(ToolErrorCode::InvalidArguments, report.firstError(), "check the layer again",
                              json{{"diagnostics", diagnosticsJson(report.diagnostics)}});
            }
            const fs::path folder = projectFolder(ctx);
            if (folder.empty()) {
                return refuse(ToolErrorCode::FailedPrecondition, "a shader layer joins the open project, and none is open",
                              "project.create or project.open first");
            }
            // The file: <project>/shaders/<name>.wgsl, or <name>-N.wgsl when that holds other bytes. Confined to the
            // project folder on its canonical form; a shaders folder or file that is a link is refused.
            const fs::path dir = folder / "shaders";
            std::error_code ec;
            if (fs::is_symlink(dir, ec)) {
                return refuse(ToolErrorCode::PermissionDenied, "the project's shaders folder is a link; a layer is written only inside the project",
                              "replace the link with a real folder");
            }
            fs::path target;
            bool reuse = false;
            for (int n = 1; n < 1000; ++n) {
                const fs::path candidate = dir / (n == 1 ? name + ".wgsl" : fmt::format("{}-{}.wgsl", name, n));
                if (fs::is_symlink(candidate, ec)) {
                    continue;
                }
                if (!fs::exists(candidate, ec)) {
                    target = candidate;
                    break;
                }
                if (const auto there = sha256File(candidate); there && *there == *sha) {
                    target = candidate;
                    reuse = true;
                    break;
                }
            }
            if (target.empty() || !inside(folder, target)) {
                return refuse(ToolErrorCode::Unavailable, "no free file name for the layer in the project's shaders folder",
                              "remove old versions of the layer's files");
            }
            auto writable = ctx.paths().forWrite(target.string());
            if (!writable) {
                return ToolResult::failure(writable.error());
            }

            json block = currentBlock(engine);
            const std::ptrdiff_t at = indexOf(block, name);
            const bool replaced = at >= 0;
            const fs::path rel = target.lexically_relative(engine.projectBlockDir());
            json entry{{"name", name}, {"path", rel.empty() ? target.generic_string() : rel.generic_string()}, {"stage", stage}, {"enabled", true}};
            if (stage == "surface") { // ADR-3345
                const SurfaceTarget on{shader.value("node", std::string{}), shader.value("material", std::string{})};
                if (auto bad = readSurfaceTarget(engine, on)) { // the scene may have changed since the check
                    return *bad;
                }
                entry["node"] = on.node;
                entry["material"] = on.material;
                if (auto bad = refuseNinthSurface(engine, name)) {
                    return *bad;
                }
            }
            if (stage == "over") { // ADR-3394
                const auto on = shader.value("layer", 0u);
                if (engine.layers().find(on) == nullptr) {
                    return refuse(ToolErrorCode::FailedPrecondition, "the layer over the picture that it reads is gone since its check",
                                  "check it again with another layer in `images`", json{{"field", "check"}});
                }
                entry["source"] = on;
            }
            json values = shader.value("inputs", json::object());
            if (replaced) {
                entry["enabled"] = block[static_cast<std::size_t>(at)].value("enabled", true);
                // Inputs that keep their name and type keep their value (ShaderLayerSet::repath); the check's are set over them.
                block[static_cast<std::size_t>(at)] = entry;
            }
            if (!values.empty()) {
                entry["values"] = values;
                if (replaced) {
                    block[static_cast<std::size_t>(at)]["values"] = values;
                }
            }
            if (!replaced) {
                block.push_back(entry);
            }
            json out{{"name", name},
                     {"stage", stage},
                     {"file", fs::path(entry.at("path").get<std::string>()).generic_string()},
                     {"replaced", replaced},
                     {"inputs", inputsJson(name, report.parsed->description)},
                     {"dryRun", dryRun},
                     {"changed", false}};
            if (dryRun) {
                json names = layerNames(engine);
                if (!replaced) {
                    names.push_back(name);
                }
                out["layers"] = names;
                return ToolResult::ok(std::move(out), fmt::format("dry run: '{}' would be {}", name, replaced ? "replaced" : "added"));
            }
            if (!reuse) {
                fs::create_directories(dir, ec);
                std::error_code canon;
                if (!inside(folder, fs::weakly_canonical(dir, canon))) {
                    return refuse(ToolErrorCode::PermissionDenied, "the shaders folder resolves outside the project",
                                  "replace the link with a real folder");
                }
                if (auto copied = copyFileAtomic(staged, target); !copied) {
                    return refuse(ToolErrorCode::Unavailable, copied.error().message, "check the project folder is writable");
                }
                ctx.noteCreatedFile(target);
            }
            ToolResult applied = applyBlock(ctx, block);
            if (!applied.success) {
                if (!reuse) {
                    fs::remove(target, ec);
                }
                return applied;
            }
            out["layers"] = layerNames(engine);
            out["changed"] = true;
            ctx.changes().note("shaders/" + name, replaced ? "replaced" : "added");
            return ToolResult::ok(std::move(out),
                                  fmt::format("{} shader layer '{}' ({}), {} input(s)", replaced ? "replaced" : "added", name, stage,
                                              report.parsed->description.inputs.size()));
        };
        registry.add(std::move(tool));
    }

    // ---- shader.set -----------------------------------------------------------------------------------------------
    {
        ai::Tool tool;
        tool.definition.name = "shader.set";
        tool.definition.title = "Change a shader layer";
        tool.definition.description =
            "Switch a shader layer on or off (`enabled`), change its `stage` (post, late or background; a surface shader "
            "keeps its own, and takes `node` and `material` to go on another model), or move it in "
            "the drawing order (`position`: 0 is first; post layers apply in this order). Its inputs are parameters: set "
            "them with parameter.set on shader/<name>/<input>. A layer that reads the scene's depth cannot be a background "
            "layer. To change its code, check the new source with "
            "shader.check under the same name and shader.add it. One undo step. `dryRun` changes nothing.";
        tool.definition.inputSchema = schema::object(
            {{"name", schema::string("The layer")},
             {"enabled", schema::boolean("Draw it (true) or skip it (false)")},
             {"stage", schema::string("post, late or background", {"post", "late", "background"})},
             {"images", anything("A layer of the stage over: {its image input: the name or id of another layer to read}")},
             {"node", schema::string("A surface shader: move it to this model")},
             {"material", schema::string("A surface shader: the one material it draws (\"\" for all of the model)")},
             {"position", schema::integer("Its place in the drawing order, 0 first", 0, 64)},
             {"dryRun", schema::boolean("Check only; change nothing")}},
            {"name"});
        tool.definition.outputSchema = schema::object(
            {{"name", schema::string("The layer")},
             {"enabled", schema::boolean("Whether it draws")},
             {"stage", schema::string("Its stage")},
             {"layers", schema::array(schema::string("name"), "Every layer, in drawing order")},
             {"dryRun", schema::boolean("Nothing was changed")},
             {"changed", schema::boolean("The project was changed")}},
            {"name", "enabled", "stage", "layers", "dryRun", "changed"}, true);
        tool.definition.annotations = editAnnotations("rebuilds the post chain, which stalls the live frame");
        tool.definition.annotations.idempotent = true;
        tool.definition.since = kApiLevel;
        tool.execute = [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const std::string name = args.value("name", std::string{});
            const bool dryRun = args.value("dryRun", false);
            json block = currentBlock(engine);
            const std::ptrdiff_t at = indexOf(block, name);
            if (at < 0) {
                return refuse(ToolErrorCode::NotFound, fmt::format("no shader layer named '{}'", name),
                              "shader.list names the layers", json{{"field", "name"}, {"layers", layerNames(engine)}});
            }
            if (!args.contains("enabled") && !args.contains("stage") && !args.contains("position") && !args.contains("node") &&
                !args.contains("material") && !args.contains("images")) {
                return refuse(ToolErrorCode::InvalidArguments, "nothing to change: no enabled, stage, images, node, material or position given",
                              "pass enabled, stage or position, a surface shader's node or material, or images");
            }
            json entry = block[static_cast<std::size_t>(at)];
            const bool surface = entry.value("stage", std::string{}) == "surface";
            if (surface && args.contains("stage")) {
                return refuse(ToolErrorCode::InvalidArguments, fmt::format("'{}' is a surface shader; it has no other stage", name),
                              "leave stage out", json{{"field", "stage"}});
            }
            const bool over = entry.value("stage", std::string{}) == "over"; // ADR-3394
            if (over && args.contains("stage")) {
                return refuse(ToolErrorCode::InvalidArguments, fmt::format("'{}' redraws a layer over the picture; it has no other stage", name),
                              "leave stage out", json{{"field", "stage"}});
            }
            if (args.contains("images")) {
                const auto* layer = engine.shaderLayers().findByName(name);
                if (!over || layer == nullptr) {
                    return refuse(ToolErrorCode::InvalidArguments, fmt::format("'{}' reads no layer over the picture", name), "leave images out",
                                  json{{"field", "images"}});
                }
                std::uint32_t on = 0;
                if (auto bad = readImage(engine, args.at("images"), layer->parsed.description.image, on)) {
                    return *bad;
                }
                entry["source"] = on;
            }
            if (args.contains("node") || args.contains("material")) { // ADR-3345
                if (!surface) {
                    return refuse(ToolErrorCode::InvalidArguments, fmt::format("'{}' draws over the picture, not on a model", name),
                                  "leave node and material out", json{{"field", "node"}});
                }
                SurfaceTarget on{args.value("node", entry.value("node", std::string{})), std::string{}};
                on.material = args.value("material", args.contains("node") ? std::string{} : entry.value("material", std::string{}));
                if (auto bad = readSurfaceTarget(engine, on)) {
                    return *bad;
                }
                entry["node"] = on.node;
                entry["material"] = on.material;
            }
            if (args.contains("enabled")) {
                if (surface && args.at("enabled").get<bool>()) {
                    if (auto bad = refuseNinthSurface(engine, name)) {
                        return *bad;
                    }
                }
                entry["enabled"] = args.at("enabled").get<bool>();
            }
            if (args.contains("stage")) {
                const std::string s = args.at("stage").get<std::string>();
                if (!shaders::layerStageFromName(s) || s == "surface" || s == "over") {
                    return refuse(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a stage", s), "post, late or background",
                                  json{{"field", "stage"}});
                }
                if (const auto* layer = engine.shaderLayers().findByName(name)) {
                    if (auto bad = refuseBackgroundDepth(name, *shaders::layerStageFromName(s), layer->parsed.description)) {
                        return *bad;
                    }
                }
                entry["stage"] = s;
            }
            block.erase(block.begin() + at);
            const std::size_t position =
                args.contains("position") ? std::min<std::size_t>(args.at("position").get<std::size_t>(), block.size())
                                          : static_cast<std::size_t>(at);
            block.insert(block.begin() + static_cast<std::ptrdiff_t>(position), entry);
            json names = json::array();
            for (const auto& e : block) {
                names.push_back(e.value("name", std::string{}));
            }
            json out{{"name", name},
                     {"enabled", entry.value("enabled", true)},
                     {"stage", entry.value("stage", std::string("post"))},
                     {"layers", names},
                     {"dryRun", dryRun},
                     {"changed", false}};
            if (dryRun) {
                return ToolResult::ok(std::move(out), fmt::format("dry run: '{}' would change", name));
            }
            if (block == currentBlock(engine)) {
                return ToolResult::ok(std::move(out), fmt::format("'{}' is already so", name));
            }
            ToolResult applied = applyBlock(ctx, block);
            if (!applied.success) {
                return applied;
            }
            out["changed"] = true;
            ctx.changes().note("shaders/" + name, "changed");
            return ToolResult::ok(std::move(out), fmt::format("shader layer '{}' changed", name));
        };
        registry.add(std::move(tool));
    }

    // ---- shader.remove --------------------------------------------------------------------------------------------
    {
        ai::Tool tool;
        tool.definition.name = "shader.remove";
        tool.definition.title = "Remove a shader layer";
        tool.definition.description =
            "Take a shader layer out of the project. Its parameters, and any route or key on them, go with it. Its file "
            "stays in the project's shaders/ folder, so undo brings the layer back as it was. One undo step. `dryRun` "
            "changes nothing.";
        tool.definition.inputSchema =
            schema::object({{"name", schema::string("The layer")}, {"dryRun", schema::boolean("Check only; change nothing")}}, {"name"});
        tool.definition.outputSchema = schema::object(
            {{"name", schema::string("The layer")},
             {"layers", schema::array(schema::string("name"), "The layers left, in drawing order")},
             {"dryRun", schema::boolean("Nothing was changed")},
             {"changed", schema::boolean("The project was changed")}},
            {"name", "layers", "dryRun", "changed"}, true);
        tool.definition.annotations = editAnnotations("rebuilds the post chain, which stalls the live frame");
        tool.definition.annotations.destructive = true;
        tool.definition.since = kApiLevel;
        tool.execute = [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const std::string name = args.value("name", std::string{});
            const bool dryRun = args.value("dryRun", false);
            json block = currentBlock(engine);
            const std::ptrdiff_t at = indexOf(block, name);
            if (at < 0) {
                return refuse(ToolErrorCode::NotFound, fmt::format("no shader layer named '{}'", name),
                              "shader.list names the layers", json{{"field", "name"}, {"layers", layerNames(engine)}});
            }
            block.erase(block.begin() + at);
            json names = json::array();
            for (const auto& e : block) {
                names.push_back(e.value("name", std::string{}));
            }
            json out{{"name", name}, {"layers", names}, {"dryRun", dryRun}, {"changed", false}};
            if (dryRun) {
                return ToolResult::ok(std::move(out), fmt::format("dry run: '{}' would be removed", name));
            }
            ToolResult applied = applyBlock(ctx, block);
            if (!applied.success) {
                return applied;
            }
            out["changed"] = true;
            ctx.changes().note("shaders/" + name, "removed");
            return ToolResult::ok(std::move(out), fmt::format("removed shader layer '{}'", name));
        };
        registry.add(std::move(tool));
    }

    // ---- shader.list ----------------------------------------------------------------------------------------------
    {
        ai::Tool tool;
        tool.definition.name = "shader.list";
        tool.definition.title = "List the shader layers";
        tool.definition.description =
            "The project's shader layers in drawing order: each one's name, stage, whether it draws, its file, its "
            "description, its passes, whether it reads the scene's depth, and its inputs with the parameter path that drives each and its value now. "
            "`opacity` is the layer's fade, with its parameter path: a route, a key, a MIDI mapping or parameter.set moves it. At 0 the layer is not "
            "drawn and costs nothing. Fade a background layer in over the one listed before it, left at 1, to cross from one to the other. "
            "A surface shader also gives its node, its material and how many parts of the scene wear it; one of the stage over "
            "gives the layer it reads in `images`. A long list comes as short rows, a page at a time (`nextOffset`): each input as its "
            "name and value (its parameter is shader/<layer>/<input>). Pass `name` for one layer with everything.";
        tool.definition.inputSchema = schema::object(
            {{"name", schema::string("One layer, with every field")},
             {"offset", schema::integer("Where to go on from: the last page's nextOffset", 0)},
             {"detail", schema::boolean("true: every field; false: short rows. Absent: every field when it is short enough")}});
        tool.definition.outputSchema = schema::object(
            {{"layers", schema::array(anything("{name, stage, enabled, file, description, passes, depth, opacity?: {parameter, value}, images?: {input: {id, name}}, node?, material?, parts?, inputs: [{name, type, "
                                               "parameter, value, default, min?, max?, choices?: [{value, name}]}], error?}"),
                                      "The layers, in drawing order")},
             {"total", schema::integer("How many layers there are")},
             {"nextOffset", anything("Pass as offset for the next page; null when these are the last")},
             {"detail", schema::boolean("Every field is here; false: short rows, whose inputs are {name, value}")}},
            {"layers"}, true);
        ai::ToolAnnotations a;
        a.readOnly = true;
        a.idempotent = true;
        a.permissions = {"read"};
        tool.definition.annotations = ai::withLive(a, ai::LiveShow::Safe);
        tool.definition.since = kApiLevel;
        tool.execute = [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const fs::path dir = engine.projectBlockDir();
            const std::string only = args.value("name", std::string{});
            std::vector<json> layers;
            for (const auto& l : engine.shaderLayers().layers()) {
                if (!only.empty() && l->name != only) {
                    continue;
                }
                json inputs = inputsJson(l->name, l->parsed.description);
                for (std::size_t i = 0; i < inputs.size() && i < l->inputParams.size(); ++i) {
                    if (const params::IParameter* p = l->inputParams[i]) {
                        json v = json::array();
                        for (std::size_t c = 0; c < p->componentCount(); ++c) {
                            v.push_back(p->baseComponent(c));
                        }
                        inputs[i]["value"] = v.size() == 1 ? v[0] : v;
                    }
                }
                const fs::path rel = l->path.lexically_relative(dir);
                json one{{"name", l->name},
                         {"stage", shaders::layerStageName(l->stage)},
                         {"enabled", l->enabled},
                         {"file", (!rel.empty() && *rel.begin() != "..") ? rel.generic_string() : l->path.generic_string()},
                         {"description", l->parsed.description.description},
                         {"passes", l->parsed.description.passes.size()},
                         {"depth", l->parsed.description.depth},
                         {"inputs", std::move(inputs)}};
                if (const params::IParameter* p = l->opacityParam) { // ADR-3390
                    one["opacity"] = json{{"parameter", p->path()}, {"value", p->baseComponent(0)}};
                }
                if (l->stage == shaders::LayerStage::Over) { // ADR-3394
                    const comp::Layer* on = engine.layers().find(l->source);
                    one["images"][l->parsed.description.image] = {{"id", l->source}, {"name", on != nullptr ? json(on->name) : json()}};
                    if (on == nullptr) {
                        one["error"] = "it draws nothing: the layer over the picture that it reads is gone (shader.set {images} gives it another)";
                    }
                }
                if (l->stage == shaders::LayerStage::Surface) { // ADR-3345
                    one["node"] = l->node;
                    if (!l->material.empty()) {
                        one["material"] = l->material;
                    }
                    scene::Composition* comp = engine.composition();
                    const bool there = comp != nullptr && std::as_const(*comp).findNode(l->node) != nullptr;
                    const std::size_t parts = there ? comp->surfaceParts(l->node, l->material).matching : 0;
                    one["parts"] = parts;
                    if (l->enabled && parts == 0) {
                        one["error"] = there ? fmt::format("it draws nothing: '{}' has no still part{} now", l->node,
                                                           l->material.empty() ? std::string{} : fmt::format(" with the material '{}'", l->material))
                                             : fmt::format("it draws nothing: there is no node '{}'", l->node);
                    }
                }
                if (!l->parseError.empty()) {
                    one["error"] = l->parseError;
                }
                layers.push_back(std::move(one));
            }
            if (!only.empty() && layers.empty()) {
                return refuse(ToolErrorCode::NotFound, fmt::format("there is no shader layer '{}'", only),
                              "shader.list with no name gives them all", json{{"field", "name"}});
            }
            // ADR-3420: every field when that is short; else short rows, a page at a time.
            const std::size_t n = layers.size();
            const bool detail = args.value("detail", !only.empty() || jsonCharacters(json(layers)) <= 12'000);
            if (!detail) {
                for (json& layer : layers) {
                    json values = json::array();
                    for (const json& input : layer["inputs"]) {
                        values.push_back(json{{"name", input.at("name")}, {"value", input.value("value", json())}});
                    }
                    layer["inputs"] = std::move(values);
                    std::vector<json> ignored;
                    layer["description"] = firstPart(layer["description"], 160, "", ignored);
                }
            }
            Page page = pageOf(layers, static_cast<std::size_t>(std::max(0.0, args.value("offset", 0.0))), n, 16'000);
            std::string summary = fmt::format("{} shader layer(s){}", n, page.next ? fmt::format("; the next from offset {}", *page.next) : "");
            return ToolResult::ok(json{{"layers", std::move(page.items)},
                                       {"total", engine.shaderLayers().size()},
                                       {"nextOffset", page.next ? json(*page.next) : json(nullptr)},
                                       {"detail", detail}},
                                  std::move(summary));
        };
        registry.add(std::move(tool));
    }
}

} // namespace avgen::api
