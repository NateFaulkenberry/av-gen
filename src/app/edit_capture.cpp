#include "app/edit_capture.hpp"

#include "app/engine.hpp"
#include "app/source_document.hpp"
#include "params/serialization.hpp"
#include "scene/composition.hpp"

#include <algorithm>
#include <memory>
#include <set>
#include <utility>

namespace avgen::app {
namespace {

nlohmann::json routesJson(const Engine& engine) {
    nlohmann::json out = nlohmann::json::array();
    for (const params::ModRoute& route : const_cast<Engine&>(engine).modulator().routes()) {
        out.push_back(params::routeToJson(route));
    }
    return out;
}

// The authored effect list as a document. Decided on this rather than on the captured list, for the
// cameras' reason: a slider that moved is a parameter edit, not a new list.
nlohmann::json effectsJson(const Engine& engine) {
    nlohmann::json out = nlohmann::json::array();
    for (const world::EffectInstance& e : engine.effects()) {
        out.push_back(e.toJson());
    }
    return out;
}

std::map<std::string, std::string> captureParents(Engine& engine) {
    std::map<std::string, std::string> out;
    if (const scene::Composition* comp = engine.composition(); comp != nullptr) {
        for (const auto& node : comp->nodes()) {
            if (node != nullptr) {
                out.emplace(node->name, node->parent);
            }
        }
    }
    return out;
}

constexpr std::string_view kCapturedBlocks[] = {"live",      "feeds",           "assets.stems", "assets.audio",
                                                "transport", "render",          "pathtrace",    "cameraShotSpans", "parkedDirector", "autoDirector",
                                                "timelineGroups", "shaders", "creativeDirection", "songAnalysis",
                                                "cameraAimFollow", "cameraContinuousTake", "sonic", "midiMappings",
                                                "composition", "palette", "performControls"};

// The scene file's keys another record holds.
constexpr std::string_view kRecordedKeys[] = {"format", "version", "nodes", "lights", "effects", "cameraDirection", "staging", "contacts"};

using NodesByName = std::map<std::string, const nlohmann::json*>;
NodesByName nodesOf(const nlohmann::json& scene) {
    NodesByName out;
    if (const auto nodes = scene.find("nodes"); nodes != scene.end() && nodes->is_array()) {
        for (const nlohmann::json& node : *nodes) {
            out.emplace(node.value("name", std::string{}), &node);
        }
    }
    return out;
}
std::vector<std::string> nodeOrder(const nlohmann::json& scene, const NodesByName& in) {
    std::vector<std::string> out;
    if (const auto nodes = scene.find("nodes"); nodes != scene.end() && nodes->is_array()) {
        for (const nlohmann::json& node : *nodes) {
            if (std::string name = node.value("name", std::string{}); in.contains(name)) {
                out.push_back(std::move(name));
            }
        }
    }
    return out;
}

// Less what a ParentChange and a MaterialTexturesChange hold.
nlohmann::json ownContent(nlohmann::json node) {
    node.erase("parent");
    node.erase("materialTextures");
    return node;
}

// The scene file of now, had no parameter moved since `bases` were read: what still differs from the one read then was
// edited as a document.
nlohmann::json withBases(Engine& engine, const params::BaseRecord& bases, bool& anyMoved) {
    const params::RecordedBases then(engine.params(), bases);
    anyMoved = then.anyMoved();
    return engine.composition()->toJson();
}

} // namespace

std::span<const std::string_view> capturedProjectBlocks() { return kCapturedBlocks; }

std::string_view recordMeasuring(std::string_view block) {
    if (block == "sequence") {
        return "timeline";
    }
    if (block == "effects") {
        return "effects";
    }
    if (block == "sources") {
        return "automation";
    }
    for (const std::string_view captured : kCapturedBlocks) {
        if (captured == block) {
            return "blocks";
        }
    }
    return {};
}

void EditCapture::beginValues(Engine& engine, const std::vector<std::string>& paths) {
    cancel();
    const Engine::AuthoredScope authored(engine);
    for (const std::string& path : paths) {
        if (const params::IParameter* parameter = engine.params().find(path); parameter != nullptr) {
            named_.emplace(path, params::basesOf(*parameter));
        }
    }
    valuesOnly_ = true;
    open_ = true;
}

void EditCapture::begin(Engine& engine, std::shared_ptr<const nlohmann::json> scene) {
    valuesOnly_ = false;
    engine.pinParameterOrigins();
    blocks_.clear();
    for (const std::string_view key : kCapturedBlocks) {
        blocks_.emplace(std::string(key), engine.projectBlock(key));
    }
    {
        const Engine::AuthoredScope authored(engine);
        // Bases rather than finals: a final carries this frame's modulation and automation, and an undo that wrote those
        // back would bake a moment of an LFO into the document.
        bases_ = params::BaseRecord(engine.params());
    }
    if (scene == nullptr) { // a scene is written as its author set it, whatever the piece holds just now (ADR-3276)
        scene = std::make_shared<const nlohmann::json>(engine.composition() != nullptr ? engine.composition()->toJson()
                                                                                       : nlohmann::json::object());
    }
    scene_ = std::move(scene);
    sequence_ = engine.sequence();
    sequenceJson_ = sequence_.toJson();
    cameras_ = ui::capturedCameraDirection(engine);
    rawCameras_ = engine.composition() != nullptr ? engine.composition()->cameraDirection() : scene::CameraDirection{};
    sequenceTargets_ = engine.sequenceTargets();
    // Unbound at once: the copy shares the live tracks' `IParameter*`, and an operation that
    // removes a parameter (a camera, a node) frees what a bound copy would still point at.
    timeline_ = engine.timeline();
    timeline_.unbind();
    timelineJson_ = timeline_.toJson();
    routes_ = engine.modulator().routes();
    routesJson_ = routesJson(engine);
    sources_ = sourcesDocument(engine);
    parents_ = captureParents(engine);
    plans_ = engine.directingPlans();
    staging_ = engine.composition() != nullptr ? engine.composition()->staging() : stage::StagingDesc{};
    stagingJson_ = stage::stagingToJson(staging_);
    effectsAuthored_ = effectsJson(engine);
    effects_ = engine.capturedEffects();
    if (const scene::Composition* comp = engine.composition(); comp != nullptr) {
        lights_ = comp->authoredLights();
        lightsRestJson_ = comp->authoredLightsRestJson();
        materialTextures_ = comp->materialTexturesJson();
        contacts_ = comp->contactRules();
    } else {
        lights_.clear();
        lightsRestJson_ = nlohmann::json();
        materialTextures_ = nlohmann::json::object();
        contacts_ = {};
    }
    open_ = true;
}

void EditCapture::cancel() {
    open_ = false;
    valuesOnly_ = false;
    named_.clear();
    bases_ = {};
    blocks_.clear();
    scene_ = nullptr;
}

ui::EditCommand EditCapture::finish(Engine& engine, std::string label) {
    ui::EditCommand command(std::move(label));
    if (!open_) {
        return ui::EditCommand{};
    }
    open_ = false;

    // ADR-2409: a values capture measured only the named bases, so only they are compared.
    if (valuesOnly_) {
        valuesOnly_ = false;
        const Engine::AuthoredScope authored(engine);
        for (const auto& [path, was] : named_) {
            const params::IParameter* parameter = engine.params().find(path);
            if (parameter == nullptr) {
                continue;
            }
            std::vector<float> now = params::basesOf(*parameter);
            if (now.size() != was.size() || now == was) {
                continue;
            }
            command.params.push_back(ui::ParamChange{path, was, std::move(now)});
        }
        std::sort(command.params.begin(), command.params.end(),
                  [](const ui::ParamChange& a, const ui::ParamChange& b) { return a.path < b.path; });
        named_.clear();
        return command;
    }

    // ---- nodes: added ones are live (undo detaches them); a destroyed one comes back from its document ----------
    const std::map<std::string, std::string> parentsNow = captureParents(engine);
    for (const auto& [name, parent] : parentsNow) {
        const auto was = parents_.find(name);
        if (was == parents_.end()) {
            command.added.emplace_back(name);
        } else if (was->second != parent) {
            command.parents.push_back(ui::ParentChange{name, was->second, parent});
        }
    }
    finishScene(engine, command);

    // ---- the Director Plans (ADR-755) ---------------------------------------------------------
    if (engine.directingPlans() != plans_) {
        auto change = std::make_unique<ui::PlanListChange>();
        change->before = std::move(plans_);
        change->after = engine.directingPlans();
        command.plans = std::move(change);
    }

    // ---- the staging description (ADR-929) ------------------------------------------------------
    if (const scene::Composition* comp = engine.composition(); comp != nullptr) {
        if (stage::stagingToJson(comp->staging()) != stagingJson_) {
            auto change = std::make_unique<ui::StagingChange>();
            change->before = std::move(staging_);
            change->after = comp->staging();
            command.staging = std::move(change);
        }
    }

    // ---- the effect list (ADR-702) --------------------------------------------------------------
    if (effectsJson(engine) != effectsAuthored_) {
        auto change = std::make_unique<ui::EffectChange>();
        change->before = std::move(effects_);
        change->after = engine.capturedEffects();
        change->routesTouched = false; // routes are AutomationChange's, never two records' (see header)
        command.effects = std::move(change);
    }

    // ---- the authored lights (ADR-2422) -----------------------------------------------------------
    // Which lights exist and of what kind; a light's numbers are parameters and come back as ParamChange.
    if (const scene::Composition* comp = engine.composition(); comp != nullptr && comp->authoredLightsRestJson() != lightsRestJson_) {
        auto change = std::make_unique<ui::LightChange>();
        change->before = std::move(lights_);
        change->after = comp->authoredLights();
        command.lights = std::move(change);
    }

    // ---- the model nodes' material textures -------------------------------------------------------
    if (const scene::Composition* comp = engine.composition(); comp != nullptr && comp->materialTexturesJson() != materialTextures_) {
        auto change = std::make_unique<ui::MaterialTexturesChange>();
        change->before = std::move(materialTextures_);
        change->after = comp->materialTexturesJson();
        command.materialTextures = std::move(change);
    }

    // ---- what answers a contact ---------------------------------------------------------------------
    if (const scene::Composition* comp = engine.composition(); comp != nullptr && !(comp->contactRules() == contacts_)) {
        auto change = std::make_unique<ui::ContactRulesChange>();
        change->before = std::move(contacts_);
        change->after = comp->contactRules();
        command.contacts = std::move(change);
    }

    // ---- the author's automation --------------------------------------------------------------
    // Unbound, as the one read before: a bound track writes the components of its parameter, an unbound one the keyed ones, and
    // the difference would record the whole timeline with every edit.
    params::Timeline timelineAfter = engine.timeline();
    timelineAfter.unbind();
    const nlohmann::json timelineNow = timelineAfter.toJson();
    const nlohmann::json routesNow = routesJson(engine);
    const bool timelineMoved = timelineNow != timelineJson_;
    const bool routesMoved = routesNow != routesJson_;
    const nlohmann::json sourcesNow = sourcesDocument(engine);
    const bool sourcesMoved = sourcesNow != sources_; // ADR-924

    // ---- the camera collection ----------------------------------------------------------------
    // Decided on the collection as authored, recorded with the bases captured into it. A camera
    // that only MOVED is a parameter edit (its `cameras/<slug>/position` base, below) and must not
    // also be recorded as a new collection.
    const scene::CameraDirection* rawNow =
        engine.composition() != nullptr ? &engine.composition()->cameraDirection() : nullptr;
    if (rawNow != nullptr && !(*rawNow == rawCameras_)) {
        auto change = std::make_unique<ui::CameraDirectionChange>();
        change->before = std::move(cameras_);
        change->after = ui::capturedCameraDirection(engine);
        command.cameras = std::move(change);
    }

    // ---- the sequence -------------------------------------------------------------------------
    // Compared by document: `seq::Sequence` has no `operator==`, and its JSON is the definition of
    // what a save keeps, which is the equality that matters for an undo.
    if (engine.sequence().toJson() != sequenceJson_) {
        auto change = std::make_unique<ui::TimelineChange>();
        change->before = std::move(sequence_);
        change->after = engine.sequence();
        command.timeline = std::move(change);
    }

    // The timeline is recorded when the AUTHOR's part of it moved. A sequence install rewrites the
    // tracks the sequence owns, and those come back with the sequence record; recording the whole
    // timeline for them as well would be harmless but would make every sequence edit look like a
    // key edit. So the sequence-owned targets are masked out of the comparison, not the record.
    if (timelineMoved && !command.timeline) {
        command.automation = std::make_unique<ui::AutomationChange>();
    } else if (timelineMoved) {
        std::vector<std::string> owned = sequenceTargets_;
        owned.insert(owned.end(), engine.sequenceTargets().begin(), engine.sequenceTargets().end());
        const auto authored = [&](const nlohmann::json& doc) {
            nlohmann::json out = doc;
            if (auto tracks = out.find("tracks"); tracks != out.end() && tracks->is_array()) {
                nlohmann::json kept = nlohmann::json::array();
                for (const auto& track : *tracks) {
                    const std::string target = track.value("target", std::string{});
                    if (std::find(owned.begin(), owned.end(), target) == owned.end()) {
                        kept.push_back(track);
                    }
                }
                *tracks = std::move(kept);
            }
            return out;
        };
        if (authored(timelineNow) != authored(timelineJson_)) {
            command.automation = std::make_unique<ui::AutomationChange>();
        }
    }
    if ((routesMoved || sourcesMoved) && !command.automation) {
        command.automation = std::make_unique<ui::AutomationChange>();
    }
    if (command.automation) {
        command.automation->before = std::move(timeline_);
        command.automation->after = std::move(timelineAfter);
        command.automation->routesTouched = routesMoved;
        if (routesMoved) {
            command.automation->routesBefore = std::move(routes_);
            command.automation->routesAfter = engine.modulator().routes();
        }
        command.automation->sourcesTouched = sourcesMoved;
        if (sourcesMoved) {
            command.automation->sourcesBefore = std::move(sources_);
            command.automation->sourcesAfter = sourcesNow;
        }
    }

    // ---- the project blocks (ADR-2397, U-14) ----------------------------------------------------------------------
    {
        auto change = std::make_unique<ui::ProjectBlocksChange>();
        for (auto& [key, was] : blocks_) {
            nlohmann::json now = engine.projectBlock(key);
            if (now != was) {
                change->before.emplace(key, std::move(was));
                change->after.emplace(key, std::move(now));
            }
        }
        if (!change->after.empty()) {
            command.blocks = std::move(change);
        }
        blocks_.clear();
    }

    // ---- parameter bases, last ----------------------------------------------------------------
    // As authored on both sides (ADR-3276): what a scenario, a cue or a look has written as the piece plays is a moment of a
    // run, and an undo must not put one into the project (ADR-264, ADR-929). A path registered during the operation is
    // its own record's (a camera, a node); one that went is kept with the command, for what comes back.
    const Engine::AuthoredScope authored(engine);
    params::BaseRecord::Walk walk(bases_);
    std::vector<bool> here(bases_.size(), false);
    for (const params::IParameter* parameter : engine.params().ordered()) {
        const std::size_t entry = parameter != nullptr ? walk.entryOf(*parameter) : params::BaseRecord::kNone;
        if (entry == params::BaseRecord::kNone) {
            continue;
        }
        here[entry] = true;
        const std::span<const float> was = bases_.values(entry);
        if (was.size() == parameter->componentCount() && params::baseDiffers(*parameter, was)) {
            command.params.push_back(ui::ParamChange{parameter->path(), {was.begin(), was.end()}, params::basesOf(*parameter)});
        }
    }
    if (command.structural()) {
        for (std::size_t i = 0; i < here.size(); ++i) {
            if (!here[i]) {
                const std::span<const float> was = bases_.values(i);
                command.departed.push_back(ui::ParamValue{std::string(bases_.path(i)), {was.begin(), was.end()}});
            }
        }
    }
    bases_ = {};
    return command;
}

void EditCapture::finishScene(Engine& engine, ui::EditCommand& command) {
    const std::shared_ptr<const nlohmann::json> held = std::exchange(scene_, nullptr);
    const nlohmann::json& was = *held;
    if (engine.composition() == nullptr) {
        return;
    }
    const Engine::AuthoredScope authored(engine);
    bool moved = false;
    const nlohmann::json same = withBases(engine, bases_, moved);
    if (same == was) {
        return; // values only, each a ParamChange
    }
    const nlohmann::json written = moved ? engine.composition()->toJson() : nlohmann::json();
    const nlohmann::json& now = moved ? written : same;
    auto change = std::make_unique<ui::SceneChange>();
    const auto keep = [&](const std::string& key) {
        change->before.emplace(key, was.value(key, nlohmann::json()));
        change->after.emplace(key, now.value(key, nlohmann::json()));
    };
    const auto at = [](const nlohmann::json& scene, const std::string& key) -> const nlohmann::json& {
        static const nlohmann::json none;
        const auto it = scene.find(key);
        return it == scene.end() ? none : *it;
    };
    std::set<std::string> keys;
    for (const nlohmann::json* side : {&was, &same}) {
        for (const auto& [key, value] : side->items()) {
            keys.insert(key);
        }
    }
    for (const std::string& key : keys) {
        if (std::find(std::begin(kRecordedKeys), std::end(kRecordedKeys), key) == std::end(kRecordedKeys) &&
            at(was, key) != at(same, key)) {
            keep(key);
        }
    }

    const nlohmann::json programs = was.value("materialPrograms", nlohmann::json::array());
    for (ui::NodeRecord& record : command.added) {
        record.bringsGround = std::none_of(programs.begin(), programs.end(), [&](const nlohmann::json& p) {
            return p.is_object() && p.value("name", std::string{}) == scene::Composition::groundProgramName(record.name);
        });
    }
    const NodesByName before = nodesOf(was);
    const NodesByName after = nodesOf(now);
    const NodesByName unmoved = nodesOf(same);
    const std::map<std::string, std::string> live = captureParents(engine);
    // A node the scene could not draw is in the document only (ADR-2151); an edit of one is an edit of the document.
    const auto undrawn = [](const NodesByName& in, const std::map<std::string, std::string>& nodes, const NodesByName& other) {
        return std::any_of(in.begin(), in.end(), [&](const auto& entry) {
            const auto there = other.find(entry.first);
            return !nodes.contains(entry.first) && (there == other.end() || *there->second != *entry.second);
        });
    };
    if (undrawn(before, parents_, unmoved) || undrawn(unmoved, live, before)) {
        keep("nodes");
        command.added.clear();
    } else {
        std::size_t place = 0;
        if (const auto nodes = was.find("nodes"); nodes != was.end()) {
            for (const nlohmann::json& node : *nodes) {
                const std::string name = node.value("name", std::string{});
                if (!after.contains(name)) {
                    ui::NodeRecord& record = command.removed.emplace_back(name);
                    record.document = node;
                    record.place = place;
                }
                ++place;
            }
        }
        for (const auto& [name, node] : before) {
            const auto it = unmoved.find(name);
            if (it != unmoved.end() && *it->second != *node && ownContent(*it->second) != ownContent(*node)) {
                change->nodesBefore.emplace(name, *node);
                change->nodesAfter.emplace(name, *after.at(name));
            }
        }
        if (nodeOrder(was, after) != nodeOrder(now, before)) {
            change->orderBefore = nodeOrder(was, before);
            change->orderAfter = nodeOrder(now, after);
        }
    }
    if (!change->before.empty() || !change->nodesBefore.empty() || !change->orderBefore.empty()) {
        change->base = engine.assetRegistry().baseDirectory();
        command.scene = std::move(change);
    }
}

} // namespace avgen::app
