// The "shaders" project block (ADR-3186): the shader layers as one document, so a transaction's snapshot and Studio's
// edit history can put them back.
//
// Before this the layers were outside every snapshot (ai/transaction.hpp said so), which is why no tool could add one
// and claim to be undoable. The block is the list the save writes -- path, stage, enabled, and the name when it was
// given -- plus each layer's input values, because a removed layer's parameters are gone and a restore that re-adds the
// layer would otherwise bring it back at its defaults.
//
// Installing it is a sync, not a reload: a layer present before and after (by name) keeps its parameters, and so the
// routes and tracks on them; one whose file changed is pointed at the new file (`ShaderLayerSet::repath`); the rest are
// added or removed, then the list is put in the block's order.

#include "app/engine.hpp"

#include "core/log.hpp"
#include "shaders/shader_safety.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>
#include <set>

namespace avgen::app {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

fs::path resolveIn(const fs::path& dir, const std::string& given) {
    const fs::path p(given);
    return (p.is_absolute() ? p : dir / p).lexically_normal();
}

std::string relativeTo(const fs::path& dir, const fs::path& file) {
    const fs::path abs = file.is_absolute() ? file.lexically_normal() : (dir / file).lexically_normal();
    const fs::path rel = abs.lexically_relative(dir.lexically_normal());
    if (!rel.empty() && *rel.begin() != "..") {
        return rel.generic_string();
    }
    return abs.generic_string();
}

bool sameFile(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    if (fs::equivalent(a, b, ec)) {
        return true;
    }
    return a.lexically_normal() == b.lexically_normal();
}

bool validLayerName(const std::string& name) {
    if (name.empty() || name.size() > 48 || !(std::isalpha(static_cast<unsigned char>(name[0])) != 0 || name[0] == '_')) {
        return false;
    }
    return std::all_of(name.begin(), name.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; });
}

} // namespace

json Engine::shadersBlockJson(const fs::path& dir) const {
    const auto& layers = shaderLayers_.layers();
    if (layers.empty()) {
        return json();
    }
    json out = json::array();
    for (const auto& layer : layers) {
        json values = json::object();
        const auto& inputs = layer->parsed.description.inputs;
        for (std::size_t i = 0; i < layer->inputParams.size() && i < inputs.size(); ++i) {
            const params::IParameter* p = layer->inputParams[i];
            if (p == nullptr) {
                continue;
            }
            json v = json::array();
            for (std::size_t c = 0; c < p->componentCount(); ++c) {
                v.push_back(p->baseComponent(c));
            }
            values[inputs[i].name] = std::move(v);
        }
        json entry{{"name", layer->name},
                   {"path", relativeTo(dir, layer->path)},
                   {"stage", shaders::layerStageName(layer->stage)},
                   {"enabled", layer->enabled},
                   {"values", std::move(values)}};
        if (layer->opacityParam != nullptr && layer->opacityParam->baseComponent(0) != 1.0f) { // ADR-3390
            entry["opacity"] = layer->opacityParam->baseComponent(0);
        }
        if (layer->stage == shaders::LayerStage::Over) { // ADR-3394
            entry["source"] = layer->source;
        }
        if (layer->stage == shaders::LayerStage::Surface) { // ADR-3345
            entry["node"] = layer->node;
            entry["material"] = layer->material;
        }
        out.push_back(std::move(entry));
    }
    return out;
}

Result<void> Engine::checkShadersBlock(const json& value, const fs::path& dir) const {
    if (value.is_null()) {
        return {};
    }
    if (!value.is_array()) {
        return fail("'shaders' must be an array");
    }
    std::set<std::string> names;
    for (std::size_t i = 0; i < value.size(); ++i) {
        const json& e = value[i];
        if (!e.is_object() || !e.contains("path") || !e["path"].is_string()) {
            return fail("shaders[{}] must be an object with a string path", i);
        }
        if (auto stage = shaders::layerStageFromName(e.value("stage", std::string("background"))); !stage) {
            return fail("shaders[{}]: {}", i, stage.error().message);
        } else if (*stage == shaders::LayerStage::Surface && (!e.contains("node") || !e["node"].is_string())) {
            return fail("shaders[{}]: a surface shader names the node whose model it draws", i); // ADR-3345
        } else if (*stage == shaders::LayerStage::Over && (!e.contains("source") || !e["source"].is_number_unsigned())) {
            return fail("shaders[{}]: a layer of the stage over names the id of the composition layer it reads", i); // ADR-3394
        }
        const fs::path file = resolveIn(dir, e["path"].get<std::string>());
        const std::string name = e.contains("name") && e["name"].is_string() ? e["name"].get<std::string>()
                                                                               : shaders::ShaderLayerSet::defaultName(file);
        if (e.contains("name") && !validLayerName(name)) {
            return fail("shaders[{}]: '{}' is not a layer name (letters, digits and _, at most 48)", i, name);
        }
        if (!names.insert(name).second) {
            return fail("shaders[{}]: two layers are named '{}'", i, name);
        }
        std::error_code ec;
        if (!fs::is_regular_file(file, ec)) {
            return fail("shaders[{}]: '{}' does not exist", i, file.string());
        }
        // A file the session has not loaded yet passes the same static guard as a shader.add (ADR-3187).
        const bool loaded = std::any_of(shaderLayers_.layers().begin(), shaderLayers_.layers().end(),
                                        [&](const auto& l) { return sameFile(l->path, file); });
        if (!loaded) {
            std::ifstream in(file, std::ios::binary);
            const std::string source((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            const shaders::SafetyReport report = shaders::checkShaderSafety(source, name);
            if (!report.ok) {
                return fail("shaders[{}]: {}", i, report.firstError());
            }
        }
    }
    return {};
}

Result<void> Engine::applyShadersBlock(const json& value, const fs::path& dir) {
    struct Wanted {
        std::string name;
        fs::path path;
        shaders::LayerStage stage = shaders::LayerStage::Background;
        bool enabled = true;
        std::string node; // ADR-3345
        std::string material;
        std::uint32_t source = 0; // ADR-3394
        float opacity = 1.0f; // ADR-3390
        json values;
    };
    std::vector<Wanted> wanted;
    if (value.is_array()) {
        for (const json& e : value) {
            Wanted w;
            w.path = resolveIn(dir, e.at("path").get<std::string>());
            w.name = e.contains("name") && e["name"].is_string() ? e["name"].get<std::string>()
                                                                 : shaders::ShaderLayerSet::defaultName(w.path);
            auto stage = shaders::layerStageFromName(e.value("stage", std::string("background")));
            if (!stage) {
                return std::unexpected(stage.error());
            }
            w.stage = *stage;
            w.enabled = e.value("enabled", true);
            w.values = e.value("values", json());
            if (e.contains("opacity") && e["opacity"].is_number()) {
                w.opacity = e["opacity"].get<float>();
            }
            if (w.stage == shaders::LayerStage::Over) {
                w.source = e.value("source", 0u);
            }
            if (w.stage == shaders::LayerStage::Surface) {
                w.node = e.value("node", std::string{});
                w.material = e.value("material", std::string{});
            }
            wanted.push_back(std::move(w));
        }
    }
    // Removed first, so a name that moves to a new file is free.
    std::vector<std::uint32_t> gone;
    for (const auto& layer : shaderLayers_.layers()) {
        // ADR-3345, ADR-3394: a surface shader, an effect on a composition layer and a picture layer are different things
        // under one name; one gives way to the other.
        const auto thing = [](shaders::LayerStage s) {
            return s == shaders::LayerStage::Surface ? 1 : s == shaders::LayerStage::Over ? 2 : 0;
        };
        const bool kept = std::any_of(wanted.begin(), wanted.end(), [&](const Wanted& w) {
            return w.name == layer->name && thing(w.stage) == thing(layer->stage);
        });
        if (!kept) {
            gone.push_back(layer->id);
        }
    }
    for (const std::uint32_t id : gone) {
        shaderLayers_.remove(id);
    }
    std::vector<std::uint32_t> order;
    for (const Wanted& w : wanted) {
        shaders::ShaderLayer* layer = shaderLayers_.findByName(w.name);
        if (layer == nullptr) {
            auto id = shaderLayers_.add(w.path, w.stage, w.name);
            if (!id) {
                return fail("shader layer '{}': {}", w.name, id.error().message);
            }
            layer = shaderLayers_.find(*id);
        } else if (!sameFile(layer->path, w.path)) {
            if (auto r = shaderLayers_.repath(layer->id, w.path); !r) {
                return fail("shader layer '{}': {}", w.name, r.error().message);
            }
        }
        layer->stage = w.stage;
        layer->enabled = w.enabled;
        layer->node = w.node;
        layer->material = w.material;
        layer->source = w.source;
        if (layer->opacityParam != nullptr) {
            layer->opacityParam->setBaseComponent(0, w.opacity);
        }
        if (w.values.is_object()) {
            const auto& inputs = layer->parsed.description.inputs;
            for (std::size_t i = 0; i < layer->inputParams.size() && i < inputs.size(); ++i) {
                params::IParameter* p = layer->inputParams[i];
                const auto it = w.values.find(inputs[i].name);
                if (p == nullptr || it == w.values.end()) {
                    continue;
                }
                const json v = it->is_array() ? *it : json::array({*it});
                for (std::size_t c = 0; c < p->componentCount() && c < v.size(); ++c) {
                    if (v[c].is_number()) {
                        p->setBaseComponent(c, v[c].get<float>());
                    } else if (v[c].is_boolean()) {
                        p->setBaseComponent(c, v[c].get<bool>() ? 1.0f : 0.0f);
                    }
                }
            }
        }
        order.push_back(layer->id);
    }
    shaderLayers_.reorder(order);
    rebind(); // routes and tracks on shader/<name>/<input> resolve against the parameters as they now are
    return {};
}

// ADR-3345. After the scene is final for the frame: a flatten makes the entities anew, so the mark on them is written
// every frame rather than kept.
void Engine::applySurfaceShaders() {
    scene::Composition* comp = composition();
    const auto& layers = shaderLayers_.layers();
    const bool any = std::any_of(layers.begin(), layers.end(), [](const auto& l) { return l->stage == shaders::LayerStage::Surface; });
    if (comp == nullptr || (!any && !surfaceShadersApplied_)) {
        return;
    }
    comp->clearSurfaceShaders();
    surfaceShadersApplied_ = any;
    for (const auto& layer : layers) {
        if (layer->stage == shaders::LayerStage::Surface && layer->enabled && !layer->untried) {
            comp->setSurfaceShader(layer->node, layer->material, layer->id);
        }
    }
}

} // namespace avgen::app
