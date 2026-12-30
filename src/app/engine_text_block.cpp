// The "composition" project block (ADR-3393): the text and shape layers over the picture (ADR-083) as one document, so
// a transaction's snapshot and Studio's edit history can put them back, and so a tool can edit them and be undone.
//
// The entries are the ones a save writes, with every value a layer's parameters hold (a save may leave out the colour of
// a glow of 0; an undone removal must not lose it). A layer the sequence made is not in it: its overlay cue owns it.
//
// Installing it is a sync, not a reload: a layer that is there before and after (by id) keeps its parameters, and so the
// routes and tracks on them. The layers of the block are put in the block's order in the places such layers have; a
// sequence's layers stay where they are.

#include "app/engine.hpp"
#include "seq/layer_sink.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <set>

namespace avgen::app {

using nlohmann::json;

namespace {

bool sequences(const comp::Layer& layer) { return seq::CompositionLayerSink::ownedName(layer.name); }

json entryOf(const comp::Layer& layer, const params::ParameterSet& params) {
    json out = layer.toJson();
    const std::string prefix = layer.parameterPath("");
    for (const std::string& path : layer.parameterPaths()) {
        const params::IParameter* p = params.find(path);
        if (p == nullptr) {
            continue;
        }
        if (p->componentCount() == 1) {
            out[path.substr(prefix.size())] = p->baseComponent(0);
            continue;
        }
        json v = json::array();
        for (std::size_t c = 0; c < p->componentCount(); ++c) {
            v.push_back(p->baseComponent(c));
        }
        out[path.substr(prefix.size())] = std::move(v);
    }
    return out;
}

} // namespace

json Engine::compositionBlockJson() const {
    json layers = json::array();
    for (const auto& layer : layers_.layers()) {
        if (!sequences(*layer)) {
            layers.push_back(entryOf(*layer, params_));
        }
    }
    if (layers.empty()) {
        return json();
    }
    return json{{"version", comp::LayerStack::kFormatVersion},
                {"reference", {{"width", layers_.reference.width}, {"height", layers_.reference.height}}},
                {"layers", std::move(layers)}};
}

Result<void> Engine::checkCompositionBlock(const json& value) const {
    if (value.is_null()) {
        return {};
    }
    try {
        comp::LayerStack scratch;
        if (auto r = scratch.fromJson(value); !r) {
            return r;
        }
        std::set<std::uint32_t> ids;
        for (const json& e : value.value("layers", json::array())) {
            const std::uint32_t id = e.value("id", 0u);
            if (id != 0 && !ids.insert(id).second) {
                return fail("composition: two layers have the id {}", id);
            }
            if (seq::CompositionLayerSink::ownedName(e.value("name", std::string{}))) {
                return fail("composition: a name that begins with '{}' is the sequence's", seq::CompositionLayerSink::kPrefix);
            }
        }
    } catch (const json::exception& e) {
        return fail("composition: {}", e.what());
    }
    return {};
}

Result<void> Engine::applyCompositionBlock(const json& value) {
    const json wanted = value.is_object() ? value.value("layers", json::array()) : json::array();
    std::vector<std::uint32_t> gone;
    for (const auto& layer : layers_.layers()) {
        const bool kept = std::any_of(wanted.begin(), wanted.end(), [&](const json& e) {
            return e.value("id", 0u) == layer->id && e.value("kind", std::string{}) == comp::layerKindName(layer->kind());
        });
        if (!sequences(*layer) && !kept) {
            gone.push_back(layer->id);
        }
    }
    timeline_.unbind(); // the tracks hold pointers into the parameters that leave
    for (const std::uint32_t id : gone) {
        layers_.removeParameters(params_, *layers_.find(id));
        layers_.remove(id);
    }
    if (value.is_object() && value.contains("reference")) {
        layers_.reference.width = value["reference"].value("width", layers_.reference.width);
        layers_.reference.height = value["reference"].value("height", layers_.reference.height);
    }
    std::vector<std::uint32_t> order;
    for (const json& e : wanted) {
        comp::Layer* layer = layers_.find(e.value("id", 0u));
        if (layer != nullptr && !sequences(*layer)) {
            if (auto r = layer->assign(e); !r) {
                return r;
            }
            for (const std::string& path : layer->parameterPaths()) {
                if (params::IParameter* p = params_.find(path); p != nullptr) {
                    p->resetFinal(); // a reader before the next frame sees what was asked for
                }
            }
        } else {
            auto made = comp::Layer::fromJson(e);
            if (!made) {
                return std::unexpected(made.error());
            }
            layer = &layers_.add(std::move(*made));
            layer->attach(params_);
        }
        order.push_back(layer->id);
    }
    layers_.loadPictures(); // ADR-3410
    std::size_t next = 0;
    for (std::size_t i = 0; i < layers_.size() && next < order.size(); ++i) {
        if (!sequences(*layers_.at(i))) {
            layers_.moveTo(order[next++], i);
        }
    }
    rebind();
    return {};
}

} // namespace avgen::app
