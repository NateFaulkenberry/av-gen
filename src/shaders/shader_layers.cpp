#include "shaders/shader_layers.hpp"

#include "core/log.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <map>

namespace avgen::shaders {

const char* layerStageName(LayerStage stage) {
    switch (stage) {
    case LayerStage::Post: return "post";
    case LayerStage::Late: return "late"; // ADR-1935
    case LayerStage::Surface: return "surface"; // ADR-3345
    case LayerStage::Over: return "over"; // ADR-3394
    case LayerStage::Background: break;
    }
    return "background";
}

Result<LayerStage> layerStageFromName(const std::string& name) {
    if (name == "background") {
        return LayerStage::Background;
    }
    if (name == "post") {
        return LayerStage::Post;
    }
    if (name == "late") { // ADR-1935
        return LayerStage::Late;
    }
    if (name == "surface") { // ADR-3345
        return LayerStage::Surface;
    }
    if (name == "over") { // ADR-3394
        return LayerStage::Over;
    }
    return fail("unknown shader stage '{}'", name);
}

namespace {

// ADR-3345: a surface shader's body is a function of a point on a model, any other's a function of the picture.
// ADR-3394: and one with an image input a function of a composition layer.
Result<void> fitsStage(const ParsedShader& parsed, LayerStage stage) {
    if (!parsed.description.surface && parsed.description.image.empty() == (stage == LayerStage::Over)) {
        return stage == LayerStage::Over
                   ? fail("'{}' has the stage over, which redraws a composition layer, and declares no input of TYPE image", parsed.description.name)
                   : fail("'{}' reads the image '{}', a composition layer: its stage is over", parsed.description.name, parsed.description.image);
    }
    if (parsed.description.surface == (stage == LayerStage::Surface)) {
        return {};
    }
    return parsed.description.surface
               ? fail("'{}' defines fn surface, which draws a model's surface: its stage is surface", parsed.description.name)
               : fail("'{}' defines mainImage, which draws over the picture: a surface shader defines fn surface(p: "
                      "SurfacePoint, base: Surface) -> Surface",
                      parsed.description.name);
}

} // namespace

ShaderLayerSet::ShaderLayerSet(params::ParameterSet& params, double watchIntervalSeconds)
    : params_(params), watcher_(watchIntervalSeconds) {}

std::string ShaderLayerSet::uniqueName(const std::string& base) const {
    std::string name = base;
    for (auto& c : name) {
        if (c == '/' || c == ' ' || c == '.') {
            c = '_';
        }
    }
    std::string candidate = name;
    for (int i = 2;; ++i) {
        const bool taken = std::any_of(layers_.begin(), layers_.end(),
                                       [&](const auto& l) { return l->name == candidate; });
        if (!taken) {
            return candidate;
        }
        candidate = name + std::to_string(i);
    }
}

std::string ShaderLayerSet::defaultName(const std::filesystem::path& path) {
    std::string name = path.stem().string();
    for (auto& c : name) {
        if (c == '/' || c == ' ' || c == '.') {
            c = '_';
        }
    }
    return name;
}

ShaderLayer* ShaderLayerSet::findByName(const std::string& name) {
    for (auto& layer : layers_) {
        if (layer->name == name) {
            return layer.get();
        }
    }
    return nullptr;
}

Result<std::uint32_t> ShaderLayerSet::add(const std::filesystem::path& path, LayerStage stage, const std::string& name) {
    auto layer = std::make_unique<ShaderLayer>();
    layer->id = nextId_++;
    layer->path = path;
    layer->stage = stage;
    layer->name = uniqueName(name.empty() ? path.stem().string() : name);
    layer->namedInProject = !name.empty() && layer->name != defaultName(path);
    if (auto r = parseInto(*layer, false); !r) {
        --nextId_;
        return std::unexpected(r.error());
    }
    watcher_.watch(path);
    const std::uint32_t id = layer->id;
    log::info("shader layer '{}' ({}) loaded: {} inputs, {} passes", layer->name, layerStageName(stage),
              layer->parsed.description.inputs.size(), layer->parsed.description.passes.size());
    if (layer->parsed.description.depth && stage == LayerStage::Background) { // ADR-3330
        log::warn("shader layer '{}' reads the scene's depth, but a background layer draws before the scene: it sees sky "
                  "everywhere. Use the stage post or late.", layer->name);
    }
    layers_.push_back(std::move(layer));
    return id;
}

Result<void> ShaderLayerSet::parseInto(ShaderLayer& layer, bool keepValues) {
    auto parsed = parseShaderFile(layer.path);
    if (!parsed) {
        layer.parseError = parsed.error().message;
        return std::unexpected(parsed.error());
    }
    if (auto fits = fitsStage(*parsed, layer.stage); !fits) {
        layer.parseError = fits.error().message;
        return fits;
    }
    std::vector<std::vector<float>> previous;
    if (keepValues) {
        for (auto* p : layer.inputParams) {
            std::vector<float> v;
            for (std::size_t c = 0; c < p->componentCount(); ++c) {
                v.push_back(p->baseComponent(c));
            }
            previous.push_back(std::move(v));
        }
        unregisterInputs(layer);
    }
    layer.parsed = std::move(*parsed);
    layer.layout = computeInputsLayout(layer.parsed.description);
    layer.moduleSource = generateModuleSource(layer.parsed.description, layer.parsed.body);
    layer.parseError.clear();
    registerInputs(layer, keepValues ? &previous : nullptr);
    return {};
}

void ShaderLayerSet::registerInputs(ShaderLayer& layer, const std::vector<std::vector<float>>* previousValues) {
    layer.inputParams.clear();
    const auto& desc = layer.parsed.description;
    for (std::size_t i = 0; i < desc.inputs.size(); ++i) {
        const auto& input = desc.inputs[i];
        const std::string path = "shader/" + layer.name + "/" + input.name;
        auto component = [&](const std::vector<float>& v, std::size_t c, float fallback) {
            return c < v.size() ? v[c] : fallback;
        };
        params::IParameter* param = nullptr;
        switch (input.type) {
        case InputType::Bool: {
            params::ParamDesc<bool> d;
            d.path = path;
            d.label = input.label;
            d.defaultValue = component(input.defaultValue, 0, 0.0f) >= 0.5f;
            d.hardMin = false;
            d.hardMax = true;
            param = &params_.add(std::move(d));
            break;
        }
        case InputType::Long: {
            params::ParamDesc<int> d;
            d.path = path;
            d.label = input.label;
            d.defaultValue = static_cast<int>(std::lround(component(input.defaultValue, 0, 0.0f)));
            d.hardMin = static_cast<int>(std::lround(component(input.minValue, 0, 0.0f)));
            d.hardMax = static_cast<int>(std::lround(component(input.maxValue, 0, 10.0f)));
            d.choices = input.choices;
            param = &params_.add(std::move(d));
            break;
        }
        case InputType::Color: {
            params::ParamDesc<glm::vec4> d;
            d.path = path;
            d.label = input.label;
            d.isColor = true;
            for (int c = 0; c < 4; ++c) {
                d.defaultValue[c] = component(input.defaultValue, static_cast<std::size_t>(c), c == 3 ? 1.0f : 0.0f);
                d.hardMin[c] = component(input.minValue, static_cast<std::size_t>(c), 0.0f);
                d.hardMax[c] = component(input.maxValue, static_cast<std::size_t>(c), 1.0f);
            }
            param = &params_.add(std::move(d));
            break;
        }
        case InputType::Point2D: {
            params::ParamDesc<glm::vec2> d;
            d.path = path;
            d.label = input.label;
            for (int c = 0; c < 2; ++c) {
                d.defaultValue[c] = component(input.defaultValue, static_cast<std::size_t>(c), 0.5f);
                d.hardMin[c] = component(input.minValue, static_cast<std::size_t>(c), 0.0f);
                d.hardMax[c] = component(input.maxValue, static_cast<std::size_t>(c), 1.0f);
            }
            param = &params_.add(std::move(d));
            break;
        }
        case InputType::Event:
        case InputType::Float:
        default: {
            params::ParamDesc<float> d;
            d.path = path;
            d.label = input.label;
            d.defaultValue = component(input.defaultValue, 0, 0.0f);
            d.hardMin = component(input.minValue, 0, 0.0f);
            d.hardMax = component(input.maxValue, 0, 1.0f);
            if (input.type == InputType::Event) {
                d.hardMin = 0.0f;
                d.hardMax = 1.0f;
            }
            param = &params_.add(std::move(d));
            break;
        }
        }
        if (previousValues != nullptr && i < previousValues->size()) {
            const auto& prev = (*previousValues)[i];
            for (std::size_t c = 0; c < param->componentCount() && c < prev.size(); ++c) {
                param->setBaseComponent(c, prev[c]);
            }
        }
        layer.inputParams.push_back(param);
    }
    if (layer.stage != LayerStage::Surface) { // ADR-3390
        params::ParamDesc<float> d;
        d.path = opacityPath(layer.name, desc);
        d.label = "Opacity";
        d.defaultValue = 1.0f;
        d.hardMin = 0.0f;
        d.hardMax = 1.0f;
        layer.opacityParam = &params_.add(std::move(d));
        layer.opacityParam->setBaseComponent(0, layer.keptOpacity);
        layer.opacityParam->resetFinal();
    }
}

std::string ShaderLayerSet::opacityPath(const std::string& name, const ShaderDescription& description) {
    const bool taken = std::any_of(description.inputs.begin(), description.inputs.end(),
                                   [](const auto& input) { return input.name == "opacity"; });
    return "shader/" + name + (taken ? "/layerOpacity" : "/opacity");
}

void ShaderLayerSet::unregisterInputs(ShaderLayer& layer) {
    for (auto* p : layer.inputParams) {
        params_.remove(p->path());
    }
    layer.inputParams.clear();
    if (layer.opacityParam != nullptr) {
        layer.keptOpacity = layer.opacityParam->baseComponent(0);
        params_.remove(layer.opacityParam->path());
        layer.opacityParam = nullptr;
    }
}

Result<void> ShaderLayerSet::repath(std::uint32_t id, const std::filesystem::path& path) {
    ShaderLayer* layer = find(id);
    if (layer == nullptr) {
        return fail("no shader layer {}", id);
    }
    auto parsed = parseShaderFile(path);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    if (auto fits = fitsStage(*parsed, layer->stage); !fits) {
        return fits;
    }
    // Values by input name and type, so an input the new version keeps keeps its value wherever it now sits.
    std::map<std::string, std::pair<InputType, std::vector<float>>> previous;
    for (std::size_t i = 0; i < layer->inputParams.size() && i < layer->parsed.description.inputs.size(); ++i) {
        const params::IParameter* p = layer->inputParams[i];
        std::vector<float> v;
        for (std::size_t c = 0; c < p->componentCount(); ++c) {
            v.push_back(p->baseComponent(c));
        }
        previous[layer->parsed.description.inputs[i].name] = {layer->parsed.description.inputs[i].type, std::move(v)};
    }
    unregisterInputs(*layer);
    watcher_.unwatch(layer->path);
    const std::string keptName = layer->name;
    layer->path = path;
    layer->parsed = std::move(*parsed);
    layer->layout = computeInputsLayout(layer->parsed.description);
    layer->moduleSource = generateModuleSource(layer->parsed.description, layer->parsed.body);
    layer->parseError.clear();
    layer->name = keptName;
    layer->namedInProject = layer->name != defaultName(path);
    std::vector<std::vector<float>> values;
    bool any = false;
    for (const auto& input : layer->parsed.description.inputs) {
        const auto it = previous.find(input.name);
        if (it != previous.end() && it->second.first == input.type) {
            values.push_back(it->second.second);
            any = true;
        } else {
            values.push_back(input.defaultValue); // registerInputs reads the defaults from the description
        }
    }
    registerInputs(*layer, any ? &values : nullptr);
    watcher_.watch(path);
    ++layer->version;
    return {};
}

void ShaderLayerSet::reorder(const std::vector<std::uint32_t>& ids) {
    std::vector<std::unique_ptr<ShaderLayer>> ordered;
    for (const std::uint32_t id : ids) {
        auto it = std::find_if(layers_.begin(), layers_.end(), [&](const auto& l) { return l && l->id == id; });
        if (it != layers_.end()) {
            ordered.push_back(std::move(*it));
        }
    }
    for (auto& rest : layers_) {
        if (rest) {
            ordered.push_back(std::move(rest));
        }
    }
    layers_ = std::move(ordered);
}

bool ShaderLayerSet::remove(std::uint32_t id) {
    auto it = std::find_if(layers_.begin(), layers_.end(), [&](const auto& l) { return l->id == id; });
    if (it == layers_.end()) {
        return false;
    }
    unregisterInputs(**it);
    watcher_.unwatch((*it)->path);
    layers_.erase(it);
    return true;
}

void ShaderLayerSet::clear() {
    for (auto& layer : layers_) {
        unregisterInputs(*layer);
    }
    layers_.clear();
    watcher_.clear();
}

ShaderLayer* ShaderLayerSet::find(std::uint32_t id) {
    for (auto& layer : layers_) {
        if (layer->id == id) {
            return layer.get();
        }
    }
    return nullptr;
}

bool ShaderLayerSet::move(std::uint32_t id, int delta) {
    auto it = std::find_if(layers_.begin(), layers_.end(), [&](const auto& l) { return l->id == id; });
    if (it == layers_.end()) {
        return false;
    }
    const auto index = static_cast<int>(it - layers_.begin());
    const int target = std::clamp(index + delta, 0, static_cast<int>(layers_.size()) - 1);
    if (target == index) {
        return false;
    }
    std::swap(layers_[static_cast<std::size_t>(index)], layers_[static_cast<std::size_t>(target)]);
    return true;
}

Result<void> ShaderLayerSet::reload(std::uint32_t id) {
    auto* layer = find(id);
    if (layer == nullptr) {
        return fail("no shader layer {}", id);
    }
    auto r = parseInto(*layer, true);
    if (!r) {
        log::error("shader '{}': {}", layer->name, r.error().message);
        return r;
    }
    ++layer->version;
    ++reloads_;
    log::info("shader '{}' reloaded (version {})", layer->name, layer->version);
    return {};
}

void ShaderLayerSet::update(const FrameTime& time, const StdUniforms& base) {
    for (const auto& changed : watcher_.poll()) {
        for (auto& layer : layers_) {
            if (layer->path == changed) {
                (void)reload(layer->id);
            }
        }
    }
    std::vector<std::vector<float>> values;
    for (auto& layer : layers_) {
        layer->std = base;
        layer->std.time = static_cast<float>(time.renderTime);
        layer->std.timeDelta = static_cast<float>(time.deltaTime);
        layer->std.frameIndex = static_cast<float>(time.frameIndex);
        values.clear();
        for (auto* p : layer->inputParams) {
            std::vector<float> v(p->componentCount());
            for (std::size_t c = 0; c < v.size(); ++c) {
                v[c] = p->finalComponent(c);
            }
            values.push_back(std::move(v));
        }
        packInputs(layer->parsed.description, layer->layout, values, layer->packedInputs);
        // ADR-3390: a fade driven by a filter never quite reaches 0; below what any display shows, it is 0.
        const float o = layer->opacityParam != nullptr ? layer->opacityParam->finalComponent(0) : 1.0f;
        layer->opacity = std::isfinite(o) ? (o < 1e-4f ? 0.0f : std::min(o, 1.0f)) : 1.0f;
    }
}

void ShaderLayerSet::detach() {
    for (auto& layer : layers_) {
        layer->savedValues.clear();
        for (auto* p : layer->inputParams) {
            std::vector<float> v;
            for (std::size_t c = 0; c < p->componentCount(); ++c) {
                v.push_back(p->baseComponent(c));
            }
            layer->savedValues.push_back(std::move(v));
        }
        layer->inputParams.clear(); // the parameter set is about to be cleared; pointers die with it
        if (layer->opacityParam != nullptr) {
            layer->keptOpacity = layer->opacityParam->baseComponent(0);
            layer->opacityParam = nullptr;
        }
    }
}

void ShaderLayerSet::reattach() {
    for (auto& layer : layers_) {
        if (!layer->inputParams.empty() || layer->opacityParam != nullptr) {
            continue; // still attached
        }
        registerInputs(*layer, layer->savedValues.empty() ? nullptr : &layer->savedValues);
        layer->savedValues.clear();
    }
}

nlohmann::json ShaderLayerSet::toJson() const {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& layer : layers_) {
        nlohmann::json entry{{"path", layer->path.string()}, {"stage", layerStageName(layer->stage)}, {"enabled", layer->enabled}};
        if (layer->namedInProject) {
            entry["name"] = layer->name; // ADR-3186
        }
        if (layer->stage == LayerStage::Over) { // ADR-3394
            entry["source"] = layer->source;
        }
        if (layer->stage == LayerStage::Surface) { // ADR-3345
            entry["node"] = layer->node;
            if (!layer->material.empty()) {
                entry["material"] = layer->material;
            }
        }
        arr.push_back(std::move(entry));
    }
    return arr;
}

Result<void> ShaderLayerSet::fromJson(const nlohmann::json& j) {
    if (!j.is_array()) {
        return fail("'shaders' must be an array");
    }
    clear();
    for (const auto& entry : j) {
        if (!entry.is_object() || !entry.contains("path")) {
            return fail("shader entry must be an object with a 'path'");
        }
        auto stage = layerStageFromName(entry.value("stage", std::string("background")));
        if (!stage) {
            return std::unexpected(stage.error());
        }
        const std::string name = entry.contains("name") && entry["name"].is_string() ? entry["name"].get<std::string>() : std::string{};
        auto id = add(entry["path"].get<std::string>(), *stage, name);
        if (!id) {
            log::warn("project shader skipped: {}", id.error().message);
            continue;
        }
        ShaderLayer* layer = find(*id);
        layer->enabled = entry.value("enabled", true);
        if (*stage == LayerStage::Over && entry.contains("source") && entry["source"].is_number_unsigned()) { // ADR-3394
            layer->source = entry["source"].get<std::uint32_t>();
        }
        if (*stage == LayerStage::Surface) { // ADR-3345
            const auto text = [&](const char* key) {
                return entry.contains(key) && entry[key].is_string() ? entry[key].get<std::string>() : std::string{};
            };
            layer->node = text("node");
            layer->material = text("material");
        }
    }
    return {};
}

} // namespace avgen::shaders
