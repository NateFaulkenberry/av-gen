#include "core/interaction_latency.hpp"
#include "ui/edit_history.hpp"

#include "app/engine.hpp"
#include "control/control_map.hpp"
#include "app/source_document.hpp"
#include "core/log.hpp"

#include <algorithm>
#include <set>
#include <optional>

namespace avgen::ui {
namespace {

const std::string kNoLabel;

} // namespace

std::size_t EditCommand::touched() const {
    // A light edit counts as the number of lights that actually entered or left, so the label
    // reads "Delete 1 light" rather than "Delete 1 thing" -- and as 1 for an edit that changed a
    // light in place, which is the fallback the sizes cannot express.
    const std::size_t lightsTouched =
        lights == nullptr
            ? 0
            : std::max<std::size_t>(lights->after.size() > lights->before.size()
                                        ? lights->after.size() - lights->before.size()
                                        : lights->before.size() - lights->after.size(),
                                    1);
    // Records of a whole domain are one thing each to the person who made the edit ("Delete camera",
    // "Add key", "Add Aurora", "Move Ground Pulse up"), whatever the size of what they rewrote.
    return params.size() + parents.size() + heroes.size() + added.size() + removed.size() +
           (timeline != nullptr ? 1 : 0) + lightsTouched + (effects != nullptr ? 1 : 0) +
           (automation != nullptr ? 1 : 0) + (cameras != nullptr ? 1 : 0) + (plans != nullptr ? 1 : 0) +
           (staging != nullptr ? 1 : 0) + (blocks != nullptr ? blocks->after.size() : 0) +
           (materialTextures != nullptr ? 1 : 0) + (contacts != nullptr ? 1 : 0) +
           (scene != nullptr ? std::max<std::size_t>(scene->before.size() + scene->nodesBefore.size(), 1) : 0);
}

std::vector<float> baseComponents(app::Engine& engine, const std::string& path) {
    const params::IParameter* p = engine.params().find(path);
    if (p == nullptr) {
        return {};
    }
    std::vector<float> out(p->componentCount());
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = p->baseComponent(i);
    }
    return out;
}

namespace {

// A node's transform lives in two places at once and both of them are read: the parameter, which is
// what the flattened scene and the project file use, and `CompositionNode::transform`, which is
// what a re-added node registers its parameters *from*. Writing only the parameter means a node
// that is deleted and undone comes back where it was before it was ever moved. So every transform
// write goes through here.
//
// This is the same trap that has cost this project time twice from the other end -- a project's
// `parameters` block overriding a hand-edited scene file. Two stores for one value is survivable
// only if every writer writes both.
void syncNodeTransform(scene::Composition& composition, const std::string& path) {
    // "nodes/<name>/<field>", and only the three transform fields.
    static constexpr std::string_view kPrefix = "nodes/";
    if (path.compare(0, kPrefix.size(), kPrefix) != 0) {
        return;
    }
    const std::size_t slash = path.find('/', kPrefix.size());
    if (slash == std::string::npos) {
        return;
    }
    const std::string name = path.substr(kPrefix.size(), slash - kPrefix.size());
    const std::string field = path.substr(slash + 1);
    scene::CompositionNode* node = composition.findNode(name);
    if (node == nullptr) {
        return;
    }
    if (field == "position" && node->positionParam != nullptr) {
        node->transform.position = node->positionParam->base();
    } else if (field == "scale" && node->scaleParam != nullptr) {
        node->transform.scale = node->scaleParam->base();
    } else if (field == "rotation" && node->rotationParam != nullptr) {
        node->transform.rotation = scene::quatFromEulerDegrees(node->rotationParam->base());
    } else if (field == "visible" && node->visibleParam != nullptr) {
        node->visible = node->visibleParam->value();
    }
}

} // namespace

bool setBaseComponents(app::Engine& engine, const std::string& path, const std::vector<float>& values) {
    params::IParameter* p = engine.params().find(path);
    if (p == nullptr || p->componentCount() != values.size()) {
        return false;
    }
    for (std::size_t i = 0; i < values.size(); ++i) {
        p->setBaseComponent(i, values[i]);
        // And the final, which is what everything that *reads* a parameter actually reads:
        // `Composition::nodeTransform` uses `value()`, not `base()`. Finals are recomputed from
        // base plus modulation at the top of every `Engine::update`, so this only brings the write
        // forward by one frame -- but that one frame is the difference between a gizmo whose
        // handle follows the object it is dragging and one that trails a frame behind it, and it
        // is the difference between an edit a test can observe and one it cannot.
        p->setFinalComponent(i, values[i]);
    }
    if (scene::Composition* composition = engine.composition()) {
        syncNodeTransform(*composition, path);
    }
    return true;
}

scene::CameraDirection capturedCameraDirection(app::Engine& engine) {
    scene::Composition* composition = engine.composition();
    if (composition == nullptr) {
        scene::CameraDirection none;
        none.ensureMainCamera();
        return none;
    }
    scene::CameraDirection out = composition->cameraDirection();
    const auto read3 = [&](const std::string& path, glm::vec3& into) {
        if (const std::vector<float> v = baseComponents(engine, path); v.size() == 3) {
            into = glm::vec3(v[0], v[1], v[2]);
        }
    };
    const auto read1 = [&](const std::string& path, float& into) {
        if (const std::vector<float> v = baseComponents(engine, path); v.size() == 1) {
            into = v[0];
        }
    };
    for (scene::CameraRig& rig : out.cameras) {
        if (rig.id == scene::kMainCamera || rig.slug.empty()) {
            continue; // the main camera's channels are `camera/*`, owned by the composition's settings
        }
        // The same channel list `Composition::registerCameraChannels` registers, so a field added
        // there and not here is a field a restored camera would lose -- and the round-trip test in
        // test_director_undo.cpp compares every one of them.
        const std::string p = rig.channelPrefix();
        read3(p + "position", rig.position);
        read3(p + "target", rig.target);
        read1(p + "fov", rig.fovDegrees);
        read1(p + "focalLength", rig.focalLength);
        read1(p + "splineT", rig.splineT);
        read1(p + "lookAhead", rig.lookAhead);
        read3(p + "splineOffset", rig.splineOffset);
        read3(p + "followOffset", rig.followOffset); // ADR-760; absent unless the rig follows
        read3(p + "aimOffset", rig.aimOffset);       // ...or aims
    }
    return out;
}

EditCommand editCameraDirection(app::Engine& engine, std::string label, scene::CameraDirection next,
                                std::string* problem) {
    EditCommand command(std::move(label));
    auto cameras = std::make_unique<CameraDirectionChange>();
    auto automation = std::make_unique<AutomationChange>();
    cameras->before = capturedCameraDirection(engine);
    // Unbound at once: the copy shares the live tracks' `IParameter*`, and deleting a camera frees
    // exactly those parameters -- a bound copy would hold dangling pointers from the next line on.
    automation->before = engine.timeline();
    automation->before.unbind();
    if (auto r = engine.setCameraDirection(std::move(next)); !r) {
        if (problem != nullptr) {
            *problem = r.error().message;
        }
        return EditCommand{};
    }
    cameras->after = capturedCameraDirection(engine);
    automation->after = engine.timeline();
    automation->after.unbind();
    if (cameras->before == cameras->after) {
        return EditCommand{};
    }
    command.cameras = std::move(cameras);
    // Only when the install actually took tracks with it (a deleted camera's automation): an edit
    // that left the timeline alone should not carry a copy of it.
    if (automation->before.toJson() != automation->after.toJson()) {
        command.automation = std::move(automation);
    }
    return command;
}

bool heroNamesNode(const world::HeroPoint& hero, const std::string& node) {
    return hero.name == node;
}

std::vector<ParamValue> authoredValues(app::Engine& engine) {
    engine.pinParameterOrigins();
    const app::Engine::AuthoredScope authored(engine);
    std::vector<ParamValue> out;
    out.reserve(engine.params().size());
    for (const params::IParameter* p : engine.params().ordered()) {
        std::vector<float>& values = out.emplace_back(ParamValue{std::string(p->path()), std::vector<float>(p->componentCount())}).values;
        for (std::size_t i = 0; i < values.size(); ++i) {
            values[i] = p->baseComponent(i);
        }
    }
    return out;
}

std::vector<ParamValue> departedValues(app::Engine& engine, std::vector<ParamValue> values) {
    std::erase_if(values, [&](const ParamValue& v) { return engine.params().find(v.path) != nullptr; });
    return values;
}

namespace {

// A relative file as `from` had it, for a scene that has since been saved into another folder.
std::filesystem::path movedFile(const app::Engine& engine, const std::filesystem::path& file, const std::filesystem::path& from) {
    const auto& registry = engine.assetRegistry();
    std::error_code ec;
    if (file.empty() || file.is_absolute() || from == registry.baseDirectory() || std::filesystem::exists(registry.resolve(file), ec) ||
        !std::filesystem::exists(from / file, ec)) {
        return file;
    }
    return registry.relativise(from / file);
}

void moveFile(const app::Engine& engine, nlohmann::json& in, const char* key, const std::filesystem::path& from) {
    if (const auto it = in.is_object() ? in.find(key) : in.end(); it != in.end() && it->is_string()) {
        *it = movedFile(engine, it->get<std::string>(), from).generic_string();
    }
}

// The scene's half of an undo or a redo: its nodes, and the parts of its file no other record holds (ADR-3242).
class SceneStep {
public:
    SceneStep(app::Engine& engine, EditApply& out) : engine_(engine), out_(out) {}

    void take(std::vector<NodeRecord>& records) {
        for (auto it = records.rbegin(); it != records.rend(); ++it) {
            if (it->held) {
                continue; // already out
            }
            it->place = comp().nodePlace(it->name);
            it->held = comp().detachNode(it->name);
            if (!it->held) {
                out_.problems.push_back("could not remove '" + it->name + "': it is not in the scene");
                continue;
            }
            it->document = nullptr;
            if (it->bringsGround) {
                comp().removeGroundProgram(it->name);
            }
            it->base = engine_.assets().baseDirectory();
            ++out_.nodesRemoved;
        }
    }

    void restore(std::vector<NodeRecord>& records) {
        std::vector<std::pair<std::string, std::string>> parents;
        for (NodeRecord& record : records) {
            if (record.held) {
                record.held->asset = movedFile(engine_, record.held->asset, record.base);
                const std::string wanted = record.held->name;
                // The node is handed over only on success. `addNode` takes by value, so moving out of
                // `held` first and then failing -- a glTF that will no longer load, a nested scene file
                // that has been deleted, a terrain that no longer validates -- destroys the node *and*
                // leaves `held` null, which this code reads as "it is in the scene". The one thing an
                // undo must never do is lose the thing it was asked to bring back.
                auto added = comp().addNode(scene::CompositionNode(std::move(*record.held)));
                if (!added) {
                    out_.problems.push_back("could not restore '" + wanted + "': " + added.error().message);
                    continue;
                }
                record.held.reset();
                if ((*added)->name != wanted) {
                    // Names are unique and the history is linear, so this should not happen. If it
                    // does, the command's parameter paths now name a node that is not there, and
                    // saying so beats writing them into the void.
                    out_.problems.push_back("'" + wanted + "' came back as '" + (*added)->name + "'");
                    record.name = (*added)->name;
                }
            } else if (!record.document.is_null() && comp().findNode(record.name) == nullptr) {
                moveFile(engine_, record.document, "asset", record.base);
                if (!put(record.document)) {
                    reread_.push_back(record.document); // it needs its neighbours to be read
                }
                if (std::string parent = record.document.value("parent", std::string{}); !parent.empty()) {
                    parents.emplace_back(record.name, std::move(parent));
                }
            } else {
                continue; // already live: a double-apply, or a command pushed without an undo
            }
            returned_.push_back(record.name);
            if (record.place != NodeRecord::kNoPlace) {
                comp().setNodePlace(record.name, record.place);
                places_.emplace_back(record.place, record.name);
            }
            ++out_.nodesAdded;
        }
        for (const auto& [node, parent] : parents) {
            if (comp().findNode(node) != nullptr) {
                static_cast<void>(comp().setParent(node, parent));
            }
        }
    }

    // After the nodes and their parents.
    void install(const SceneChange* change, bool forward) {
        std::map<std::string, nlohmann::json> blocks;
        std::map<std::string, nlohmann::json> contents;
        if (change != nullptr) {
            for (const auto& [name, document] : forward ? change->nodesAfter : change->nodesBefore) {
                nlohmann::json node = document;
                moveFile(engine_, node, "asset", change->base);
                // A padlock set by hand since is how somebody works, not a step: it stays unless this edit moved it.
                const auto& other = forward ? change->nodesBefore : change->nodesAfter;
                const auto was = other.find(name);
                if (const scene::CompositionNode* live = comp().findNode(name);
                    live != nullptr && was != other.end() && was->second.value("locked", false) == node.value("locked", false)) {
                    if (live->locked) {
                        node["locked"] = true;
                    } else {
                        node.erase("locked");
                    }
                }
                if (!replace(name, node)) {
                    contents.emplace(name, std::move(node));
                }
                ++out_.scenePartsInstalled;
            }
            for (const auto& [key, value] : forward ? change->after : change->before) {
                nlohmann::json block = value;
                if (key == "environment") {
                    moveFile(engine_, block, "map", change->base);
                    moveFile(engine_, block, "lightRig", change->base);
                }
                if (!inPlace(key, block)) {
                    blocks.emplace(key, std::move(block));
                }
                ++out_.scenePartsInstalled;
            }
            const std::vector<std::string>& order = forward ? change->orderAfter : change->orderBefore;
            for (std::size_t i = 0; i < order.size(); ++i) {
                comp().setNodePlace(order[i], i);
            }
        }
        if (!blocks.empty() || !contents.empty() || !reread_.empty()) {
            reread(blocks, contents);
        }
        if (!returned_.empty()) {
            comp().nodesReturned(returned_);
        }
    }

    [[nodiscard]] bool readAgain() const { return readAgain_; }

private:
    [[nodiscard]] scene::Composition& comp() const { return *engine_.composition(); }

    bool put(const nlohmann::json& document) {
        auto node = comp().readNode(document);
        return node && comp().addNode(std::move(**node)).has_value();
    }

    // What a node takes while it stands, whatever it costs to build. False: it has to be read again.
    bool change(scene::CompositionNode& node, const nlohmann::json& document) {
        nlohmann::json live = comp().nodeToJson(node.name);
        const auto crowdOf = [](const nlohmann::json& of) {
            const auto it = of.find("animation");
            return it != of.end() ? it->value("crowd", std::string{}) : std::string{};
        };
        const auto rest = [](nlohmann::json of) {
            of.erase("locked");
            of.erase("parent");
            if (const auto it = of.find("animation"); it != of.end()) {
                it->erase("crowd");
                if (it->empty()) {
                    of.erase("animation");
                }
            }
            return of;
        };
        if (rest(std::move(live)) != rest(document)) {
            return false;
        }
        node.locked = document.value("locked", false);
        if (const std::string crowd = crowdOf(document); crowd != node.animation.crowd) {
            comp().setNodeCrowd(node.name, crowd);
            comp().setCrowdDesc(comp().crowdDesc()); // its members are counted when it is installed
        }
        return true;
    }

    // One node read again where it stands, its children and its parent as they are.
    bool replace(const std::string& name, const nlohmann::json& document) {
        scene::CompositionNode* old = comp().findNode(name);
        if (old == nullptr) {
            return false;
        }
        if (change(*old, document)) {
            return true;
        }
        auto node = comp().readNode(document);
        if (!node) {
            return false;
        }
        const std::string parent = old->parent;
        const std::size_t place = comp().nodePlace(name);
        std::vector<std::string> children;
        for (const auto& n : comp().nodes()) {
            if (n->parent == name) {
                children.push_back(n->name);
            }
        }
        auto held = comp().detachNode(name);
        const bool read = comp().addNode(std::move(**node)).has_value();
        if (!read) {
            static_cast<void>(comp().addNode(std::move(*held)));
        }
        static_cast<void>(comp().setParent(name, parent));
        for (const std::string& child : children) {
            static_cast<void>(comp().setParent(child, name));
        }
        comp().setNodePlace(name, place);
        returned_.push_back(name);
        return read;
    }

    // The keys the scene takes while it runs. False: it has to be read again.
    bool inPlace(const std::string& key, const nlohmann::json& value) {
        const auto installed = [&](const auto& r) {
            if (!r) {
                out_.problems.push_back(r.error().message);
            }
            return true;
        };
        if (key == "environment" && !value.is_null()) {
            const nlohmann::json live = comp().toJson();
            nlohmann::json wanted = live;
            wanted[key] = value;
            return comp().takeInPlace(live, wanted);
        }
        if (key == "crowd") {
            auto crowd = value.is_null() ? Result<crowd::CrowdDesc>(crowd::CrowdDesc{}) : crowd::crowdFromJson(value);
            if (crowd) {
                comp().setCrowdDesc(std::move(*crowd));
            }
            return installed(crowd);
        }
        if (key == "fields") {
            auto fields = value.is_null() ? Result<std::vector<entity::FieldDesc>>(std::vector<entity::FieldDesc>{}) : entity::fieldsFromJson(value);
            return fields ? installed(comp().setFields(std::move(*fields))) : installed(fields);
        }
        if (key == "heroes") {
            std::vector<world::HeroPoint> heroes;
            for (const nlohmann::json& one : value) {
                auto hero = world::HeroPoint::fromJson(one);
                if (!hero) {
                    return installed(hero);
                }
                heroes.push_back(std::move(*hero));
            }
            return installed(comp().setHeroes(std::move(heroes)));
        }
        return false;
    }

    // Everything else is read by the scene file's own reader: the scene as it is, with those parts as they were.
    void reread(const std::map<std::string, nlohmann::json>& blocks, const std::map<std::string, nlohmann::json>& contents) {
        nlohmann::json document = comp().toJson();
        nlohmann::json& nodes = document["nodes"];
        for (nlohmann::json& node : nodes) {
            if (const auto it = contents.find(node.value("name", std::string{})); it != contents.end()) {
                const nlohmann::json parent = node.value("parent", nlohmann::json());
                node = it->second;
                node.erase("parent");
                if (!parent.is_null()) {
                    node["parent"] = parent;
                }
            }
        }
        for (const nlohmann::json& node : reread_) {
            nodes.push_back(node);
        }
        for (const auto& [key, value] : blocks) {
            if (value.is_null()) {
                document.erase(key);
            } else {
                document[key] = value;
            }
        }
        readAgain_ = true;
        if (auto r = engine_.rereadScene(document); !r) {
            out_.problems.push_back(r.error().message);
            return;
        }
        // A ground material the reading made for a terrain is the next frame's to make, as it was after the edit.
        std::set<std::string> written;
        for (const nlohmann::json& program : document.value("materialPrograms", nlohmann::json::array())) {
            written.insert(program.is_object() ? program.value("name", std::string{}) : std::string{});
        }
        for (const auto& node : comp().nodes()) {
            if (node->kind == scene::NodeKind::Terrain && !written.contains(scene::Composition::groundProgramName(node->name))) {
                comp().removeGroundProgram(node->name);
            }
        }
        for (const auto& [place, name] : places_) {
            comp().setNodePlace(name, place);
        }
    }

    app::Engine& engine_;
    EditApply& out_;
    bool readAgain_ = false;
    std::vector<nlohmann::json> reread_;                      // nodes to come back with the whole scene
    std::vector<std::string> returned_;                       // nodes that came back
    std::vector<std::pair<std::size_t, std::string>> places_; // and where they stood
};

} // namespace

EditApply applyEdit(app::Engine& engine, EditCommand& command, bool forward) {
    EditApply out;
    // ADR-3271: a change outside the scene (a pencil drawing) is done first, and a command that holds only that is done: it
    // opens no interaction record and reaches neither the engine nor the composition.
    if (command.external != nullptr && command.external->apply) {
        command.external->apply(forward);
    }
    if (command.externalOnly()) {
        return out;
    }
    // Every structural edit the editor makes goes through here -- a brush stroke, a delete, a
    // re-parent, an undo, a redo -- so this is the one hook that covers them all. Opened only when
    // nothing is open: `setNodesHero` opens a `HeroStar` record before calling this, and a star
    // relabelled as a generic world edit would put two different interactions in one distribution.
    const bool ownsRecord = !core::interactions().open();
    if (ownsRecord) {
        core::interactions().beginWithoutInput(core::Interaction::WorldEdit);
        core::interactions().markCommand();
        core::applyInjectedDelayForOpenInteraction();
    }

    // ADR-3276: what an undo or a redo changes in the scene beyond the project's own records is for the next save.
    std::optional<app::Engine::SceneEditScope> sceneEdit;
    if (command.structural() || command.materialTextures != nullptr || command.contacts != nullptr) {
        sceneEdit.emplace(engine);
    }
    // ADR-3242: what the edit did not touch keeps its value, and what leaves takes its values into the command.
    std::vector<ParamValue> values;
    if (command.structural()) {
        values = authoredValues(engine);
    }

    // The sequencer's half, first and on its own terms. It is settled before the composition is
    // even looked for, because a sequence edit does not need one -- and because `setSequence`
    // bakes, which wants the scene as it will be rather than as it was.
    if (command.timeline != nullptr) {
        const TimelineChange& change = *command.timeline;
        if (change.clipsTouched) {
            // Before the sequence, not after: installing clips re-mixes the piece, and the bake
            // reads the mix's duration.
            if (auto r = engine.setAudioClips(forward ? change.clipsAfter : change.clipsBefore); !r) {
                out.problems.push_back(r.error().message);
            }
        }
        if (auto r = engine.setSequence(forward ? change.after : change.before); !r) {
            out.problems.push_back(r.error().message);
        } else {
            out.timelinesInstalled = 1;
        }
    }

    // The Director Plans (ADR-755): plain values the engine holds and nothing derives from, so they
    // can go first and need no rebind.
    if (command.plans != nullptr) {
        engine.directingPlans() = forward ? command.plans->after : command.plans->before;
    }

    // The author's automation (ADR-752), AFTER the sequence. The record holds the whole timeline as
    // it was captured, the tracks the sequence baked included -- so the sequence must already be the
    // side being restored when it lands: `setSequence` above re-baked exactly those tracks (a bake
    // is a pure function of the sequence) and set the engine's owned targets to match, and this
    // overwrite puts every track back in its captured order. The other order duplicates them: the
    // sequence's install erases only the targets the *outgoing* install owned, so it would append a
    // second copy beside the ones this restored. Found by the redo arm of test_director_undo.cpp.
    //
    // Before the cameras: a camera that comes back must find the tracks aimed at it already here.
    // The copies carry whatever `IParameter*` was bound when they were captured, so they are
    // unbound on arrival; a later rebind (`setCameraDirection`'s, or the one this function ends
    // with) binds them to live parameters.
    if (command.automation != nullptr) {
        const AutomationChange& change = *command.automation;
        engine.timeline() = forward ? change.after : change.before;
        engine.timeline().unbind();
        // ADR-924: the sources before the routes that read them; the rebind this function ends with
        // binds both.
        if (change.sourcesTouched) {
            if (auto r = app::setSourcesDocument(engine, forward ? change.sourcesAfter : change.sourcesBefore); !r) {
                out.problems.push_back(r.error().message);
            }
        }
        if (change.routesTouched) {
            engine.modulator().routes() = forward ? change.routesAfter : change.routesBefore;
        }
        out.automationInstalled = 1;
    }

    // The camera collection (ADR-752), last of the three: after the automation it needs present, and
    // before the composition check below, because `setCameraDirection` needs a composition and says
    // so in its own words. The sequence's bake names no camera, so nothing above depended on it.
    if (command.cameras != nullptr) {
        const CameraDirectionChange& change = *command.cameras;
        if (auto r = engine.setCameraDirection(forward ? change.after : change.before); !r) {
            out.problems.push_back(r.error().message);
        } else {
            out.cameraDirectionsInstalled = 1;
        }
    }


    // The authored lights, before the composition null-check below rejects the command, because a
    // light list needs a composition and says so in its own words.
    if (command.lights != nullptr) {
        if (scene::Composition* comp = engine.composition(); comp != nullptr) {
            const LightChange& change = *command.lights;
            if (auto r = comp->setAuthoredLights(forward ? change.after : change.before); !r) {
                out.problems.push_back(r.error().message);
            } else {
                out.lightListsInstalled = 1;
                // `setAuthoredLights` re-registers the parameters, which invalidates every raw
                // `IParameter*` a route or a track is holding. The rebind at the end of this
                // function is what puts them back -- without it an undone delete would restore the
                // light and leave its automation silently disconnected, which is the defect the
                // node path already documents.
            }
        } else {
            out.problems.push_back("there is no composition to light");
        }
    }

    // Material textures of model nodes: a scene key, set before the parameters so a rebuild they cause sees it.
    if (command.materialTextures != nullptr) {
        if (scene::Composition* comp = engine.composition(); comp != nullptr) {
            if (auto r = comp->setMaterialTexturesJson(forward ? command.materialTextures->after : command.materialTextures->before); !r) {
                out.problems.push_back(r.error().message);
            } else {
                out.materialTexturesInstalled = 1;
            }
        } else {
            out.problems.push_back("there is no composition to edit");
        }
    }

    // The effect list (ADR-702), also before the composition check: `Engine::setEffects` owns the
    // list and writes it through to a composition when there is one, and re-registers the `fx/...`
    // parameters -- so a ParamChange in the same command lands on the parameters this installed.
    if (command.effects != nullptr) {
        const EffectChange& change = *command.effects;
        if (change.routesTouched) {
            // Before the list, so the rebind `setEffects` ends with binds the routes that belong
            // to the list it installs.
            engine.modulator().routes() = forward ? change.routesAfter : change.routesBefore;
        }
        if (auto r = engine.setEffects(forward ? change.after : change.before); !r) {
            out.problems.push_back(r.error().message);
        } else {
            out.effectListsInstalled = 1;
        }
    }

    // The staging description (ADR-929), after the effects and before the parameters, so a
    // ParamChange on a set piece's knob lands on the parameter this re-registered.
    if (command.staging != nullptr) {
        if (auto r = engine.setStaging(forward ? command.staging->after : command.staging->before); !r) {
            out.problems.push_back(r.error().message);
        } else {
            out.stagingsInstalled = 1;
        }
    }

    if (command.contacts != nullptr) {
        if (scene::Composition* comp = engine.composition(); comp != nullptr) {
            comp->setContactRules(forward ? command.contacts->after : command.contacts->before);
            out.contactRulesInstalled = 1; // the signals they send are bound by the rebind at the end
        } else {
            out.problems.push_back("there is no composition to edit");
        }
    }

    // The project blocks (ADR-2397, U-14): the live block, the feeds, the stems, the audio, the tempo, the render
    // settings. They need no composition.
    if (command.blocks != nullptr) {
        std::map<std::string, nlohmann::json> blocks = forward ? command.blocks->after : command.blocks->before;
        // ADR-3320: the person edits MIDI mappings outside this history, so only what the step changed moves.
        if (const auto midi = blocks.find("midiMappings"); midi != blocks.end()) {
            const auto& other = forward ? command.blocks->before : command.blocks->after;
            midi->second = control::mergeMidiMappingsBlock(engine.projectBlock("midiMappings"), other.at("midiMappings"),
                                                           midi->second);
        }
        if (auto r = engine.applyProjectBlocks(blocks, app::Engine::BlockFiles::AsRecorded); !r) {
            out.problems.push_back(r.error().message);
        } else {
            out.projectBlocksInstalled = 1;
        }
    }

    scene::Composition* composition = engine.composition();
    if (composition == nullptr) {
        // Not a failure when the command was the sequencer's: there was nothing here for a
        // composition to do.
        if ((command.timeline == nullptr && command.lights == nullptr && command.effects == nullptr &&
             command.automation == nullptr && command.cameras == nullptr && command.plans == nullptr &&
             command.staging == nullptr && command.blocks == nullptr && command.materialTextures == nullptr &&
             command.contacts == nullptr && command.scene == nullptr) ||
            !command.params.empty() ||
            command.structural() || !command.heroes.empty()) {
            out.problems.push_back("there is no composition to edit");
        }
        if (command.automation != nullptr) {
            engine.rebind(); // the timeline was replaced above and nothing else will bind it
        }
        if (ownsRecord) {
            // Nothing was edited, so there is no latency to book. Abandoned rather than filed: a
            // refused edit filed at its own speed is the fastest interaction in the table and the
            // one that never happened.
            core::interactions().abandon();
        }
        return out;
    }

    // Nodes are settled before the parents and the parameters, so that a parameter path or a parent
    // name the command carries has something to land on.
    SceneStep step(engine, out);
    // The values of what has left: read before a node of the same name comes in.
    std::vector<ParamValue> gone;
    const auto left = [&] {
        std::erase_if(values, [&](ParamValue& v) {
            if (engine.params().find(v.path) != nullptr) {
                return false;
            }
            gone.push_back(std::move(v));
            return true;
        });
    };

    // Removals first, in *both* directions, and the reason is name recycling. `Composition::uniqueName`
    // hands out the first free name, so a Replace stroke that erases `fern_2` and paints a fern in
    // its place gets `fern_2` back for the new one. Restore the old `fern_2` while the new one is
    // still in the scene and it is renamed on the way in -- and then every parameter path, selection
    // record and label in the command names a node that is not there. Freeing the names before
    // handing them back costs nothing and makes the collision impossible.
    if (forward) {
        step.take(command.removed);
        left();
        step.restore(command.added);
    } else {
        step.take(command.added);
        left();
        step.restore(command.removed);
    }

    for (const ParentChange& change : command.parents) {
        const std::string& want = forward ? change.after : change.before;
        if (auto ok = composition->setParent(change.node, want); !ok) {
            out.problems.push_back(ok.error().message);
        } else {
            ++out.parentsSet;
        }
    }
    if (command.structural()) {
        step.install(command.scene.get(), forward);
        composition = engine.composition(); // it may have been read again
        left();
        std::vector<ParamValue> back;
        {
            const app::Engine::AuthoredScope authored(engine);
            for (ParamValue& v : values) {
                if (baseComponents(engine, v.path) != v.values) {
                    back.push_back(std::move(v));
                }
            }
        }
        for (const auto* put : {&back, &command.departed}) {
            for (const ParamValue& v : *put) {
                static_cast<void>(setBaseComponents(engine, v.path, v.values));
            }
        }
        command.departed = std::move(gone);
    }

    for (const ParamChange& change : command.params) {
        const std::vector<float>& want = forward ? change.after : change.before;
        if (want.empty()) {
            continue;
        }
        if (!setBaseComponents(engine, change.path, want)) {
            out.problems.push_back("'" + change.path + "' is no longer a parameter of that shape");
            continue;
        }
        ++out.paramsWritten;
    }

    // Heroes last, and as a whole list: `setHeroes` validates the set and rejects all of it if one
    // member is bad, so the list is assembled first and handed over once. A rejected set is reported
    // rather than half-applied -- a scene with a hero the director cannot use is worse than a scene
    // where the toggle plainly did not work.
    if (!command.heroes.empty()) {
        std::vector<world::HeroPoint> heroes = composition->heroes();
        for (const HeroChange& change : command.heroes) {
            std::erase_if(heroes, [&](const world::HeroPoint& hero) { return heroNamesNode(hero, change.node); });
            const std::vector<world::HeroPoint>& want = forward ? change.after : change.before;
            heroes.insert(heroes.end(), want.begin(), want.end());
        }
        // Ranked, because that is how the director reads them: `briefFromHeroes` takes the first as
        // the subject. Stable, so heroes of equal importance stay in the order they were declared
        // in -- which makes "designate the subject first" a rule that works.
        std::stable_sort(heroes.begin(), heroes.end(),
                         [](const world::HeroPoint& a, const world::HeroPoint& b) {
                             return a.importance > b.importance;
                         });
        if (auto ok = composition->setHeroes(std::move(heroes)); !ok) {
            out.problems.push_back(ok.error().message);
        } else {
            out.heroesSet += command.heroes.size();
        }
    }

    // Once, at the end. A node that came back brings its parameter paths with it, and the routes
    // and timeline tracks aimed at those paths were dropped when it left.
    engine.rebind();
    if (step.readAgain()) {
        engine.settleRereadScene();
    }
    // T3: the authoritative state has taken the edit. Note what is *not* done here -- the flatten
    // the edit asked for is paid by the next `Engine::update`, which is where T4 lands, so a
    // structural edit's model change and its evaluated consequence are a frame apart by
    // construction. The log reports that frame rather than hiding it inside T3.
    core::interactions().markModel();
    return out;
}

void EditHistory::push(EditCommand command) {
    if (command.empty()) {
        return;
    }
    redo_.clear();
    redoIds_.clear();
    undo_.push_back(std::move(command));
    undoIds_.push_back(nextId_++);
    ++revision_;
    trim();
    if (observer_) {
        observer_(Change::Push, &undo_.back(), true);
    }
}

std::uint64_t EditHistory::stateId() const {
    return undoIds_.empty() ? baseId_ : undoIds_.back();
}

bool EditHistory::isUndone(std::uint64_t state) const {
    return state != 0 && std::find(redoIds_.begin(), redoIds_.end(), state) != redoIds_.end();
}

bool EditHistory::relabel(std::uint64_t state, std::string label) {
    for (std::size_t i = 0; i < undoIds_.size() && i < undo_.size(); ++i) {
        if (undoIds_[i] == state) {
            undo_[i].label = std::move(label);
            return true;
        }
    }
    for (std::size_t i = 0; i < redoIds_.size() && i < redo_.size(); ++i) {
        if (redoIds_[i] == state) {
            redo_[i].label = std::move(label);
            return true;
        }
    }
    return false;
}

bool EditHistory::setAuthor(std::uint64_t state, std::string author) {
    for (std::size_t i = 0; i < undoIds_.size() && i < undo_.size(); ++i) {
        if (undoIds_[i] == state) {
            undo_[i].author = std::move(author);
            return true;
        }
    }
    for (std::size_t i = 0; i < redoIds_.size() && i < redo_.size(); ++i) {
        if (redoIds_[i] == state) {
            redo_[i].author = std::move(author);
            return true;
        }
    }
    return false;
}

bool EditHistory::setAffected(std::uint64_t state, nlohmann::json affected) {
    for (std::size_t i = 0; i < undoIds_.size() && i < undo_.size(); ++i) {
        if (undoIds_[i] == state) {
            undo_[i].affected = std::move(affected);
            return true;
        }
    }
    for (std::size_t i = 0; i < redoIds_.size() && i < redo_.size(); ++i) {
        if (redoIds_[i] == state) {
            redo_[i].affected = std::move(affected);
            return true;
        }
    }
    return false;
}

std::vector<EditHistory::Entry> EditHistory::undoEntries() const {
    std::vector<Entry> out;
    out.reserve(undo_.size());
    for (std::size_t i = 0; i < undo_.size() && i < undoIds_.size(); ++i) {
        out.push_back({undoIds_[i], &undo_[i], false});
    }
    return out;
}

std::vector<EditHistory::Entry> EditHistory::redoEntries() const {
    // The redo stack is kept with the next-to-be-redone LAST (it is a stack); the list shows it first.
    std::vector<Entry> out;
    out.reserve(redo_.size());
    for (std::size_t i = redo_.size(); i-- > 0;) {
        if (i < redoIds_.size()) {
            out.push_back({redoIds_[i], &redo_[i], true});
        }
    }
    return out;
}

std::string authorLabel(const EditCommand& command) { return command.author.empty() ? std::string("You") : command.author; }

nlohmann::json compactAffected(const nlohmann::json& affected, std::size_t cap) {
    if (affected.is_array()) {
        if (affected.size() <= cap) {
            return affected;
        }
        nlohmann::json out = nlohmann::json::array();
        for (std::size_t i = 0; i < cap; ++i) {
            out.push_back(affected[i]);
        }
        return out;
    }
    if (!affected.is_object()) {
        return affected;
    }
    nlohmann::json out = nlohmann::json::object();
    for (const auto& [key, value] : affected.items()) {
        if (value.is_array() && value.size() > cap) {
            out[key] = compactAffected(value, cap);
            out[key + "More"] = value.size() - cap; // "changedMore": 1180
        } else {
            out[key] = compactAffected(value, cap);
        }
    }
    return out;
}

void EditHistory::trim() {
    if (capacity_ == 0) {
        return;
    }
    while (undo_.size() > capacity_) {
        undo_.erase(undo_.begin());
        // The dropped command's state becomes the empty-stack state: with it gone, "undo everything"
        // lands on the document as it stood *after* that command, not on the one the session opened
        // with. Without this the save marker could match a state the history can no longer reach.
        if (!undoIds_.empty()) {
            baseId_ = undoIds_.front();
            undoIds_.erase(undoIds_.begin());
        }
    }
}

std::size_t EditHistory::dropExternal(const std::function<bool(const ExternalChange&)>& gone) {
    std::size_t dropped = 0;
    const auto sweep = [&](std::vector<EditCommand>& stack, std::vector<std::uint64_t>& ids) {
        const bool parallel = ids.size() == stack.size();
        for (std::size_t i = stack.size(); i-- > 0;) {
            if (stack[i].externalOnly() && gone(*stack[i].external)) {
                stack.erase(stack.begin() + static_cast<std::ptrdiff_t>(i));
                if (parallel) {
                    ids.erase(ids.begin() + static_cast<std::ptrdiff_t>(i));
                }
                ++dropped;
            }
        }
    };
    sweep(undo_, undoIds_);
    sweep(redo_, redoIds_);
    if (dropped > 0) {
        ++revision_;
    }
    return dropped;
}

const std::string& EditHistory::undoLabel() const {
    return undo_.empty() ? kNoLabel : undo_.back().label;
}

const std::string& EditHistory::redoLabel() const {
    return redo_.empty() ? kNoLabel : redo_.back().label;
}

EditApply EditHistory::undo(app::Engine& engine, std::vector<std::string>* selection) {
    EditApply out;
    if (undo_.empty()) {
        out.problems.push_back("nothing to undo");
        return out;
    }
    EditCommand command = std::move(undo_.back());
    undo_.pop_back();
    out = applyEdit(engine, command, false);
    if (selection != nullptr) {
        *selection = command.selectionBefore;
    }
    redo_.push_back(std::move(command));
    if (!undoIds_.empty()) {
        redoIds_.push_back(undoIds_.back());
        undoIds_.pop_back();
    }
    ++revision_;
    if (observer_) {
        observer_(Change::Undo, &redo_.back(), out.ok());
    }
    return out;
}

EditApply EditHistory::redo(app::Engine& engine, std::vector<std::string>* selection) {
    EditApply out;
    if (redo_.empty()) {
        out.problems.push_back("nothing to redo");
        return out;
    }
    EditCommand command = std::move(redo_.back());
    redo_.pop_back();
    out = applyEdit(engine, command, true);
    if (selection != nullptr) {
        *selection = command.selectionAfter;
    }
    undo_.push_back(std::move(command));
    if (!redoIds_.empty()) {
        undoIds_.push_back(redoIds_.back());
        redoIds_.pop_back();
    }
    ++revision_;
    if (observer_) {
        observer_(Change::Redo, &undo_.back(), out.ok());
    }
    return out;
}

void EditHistory::clear() {
    undo_.clear();
    redo_.clear();
    undoIds_.clear();
    redoIds_.clear();
    // A fresh identity rather than back to zero: a cleared history describes a different document
    // -- a project was loaded, a scene swapped -- and a save marker taken before the clear must not
    // match the state after it.
    baseId_ = nextId_++;
    ++revision_;
    dragging_ = false;
    drag_ = EditCommand{};
    if (observer_) {
        observer_(Change::Clear, nullptr, true);
    }
}

std::vector<std::string> EditHistory::redoLabels() const {
    std::vector<std::string> out;
    out.reserve(redo_.size());
    // `redo_` has the next one to redo at the back, so walking backwards puts it first.
    for (auto it = redo_.rbegin(); it != redo_.rend(); ++it) {
        out.push_back(it->label);
    }
    return out;
}

std::vector<std::string> EditHistory::labels() const {
    std::vector<std::string> out;
    out.reserve(undo_.size());
    for (const EditCommand& command : undo_) {
        out.push_back(command.label);
    }
    return out;
}

void EditHistory::beginDrag(app::Engine& engine, std::string label, const std::vector<std::string>& paths,
                            std::vector<std::string> selection) {
    if (dragging_) {
        // A drag that was never closed. Commit it rather than losing it: the alternative is an
        // edit that happened and cannot be taken back, which is the one outcome undo exists to
        // prevent.
        commitDrag(engine);
    }
    drag_ = EditCommand(std::move(label));
    drag_.selectionBefore = selection;
    drag_.selectionAfter = std::move(selection);
    const app::Engine::AuthoredScope authored(engine); // as a tool's edit is measured (ADR-3276)
    for (const std::string& path : paths) {
        std::vector<float> before = baseComponents(engine, path);
        if (before.empty()) {
            continue;
        }
        drag_.params.push_back(ParamChange{path, std::move(before), {}});
    }
    dragging_ = true;
}

void EditHistory::commitDrag(app::Engine& engine) {
    if (!dragging_) {
        return;
    }
    dragging_ = false;
    EditCommand command = std::move(drag_);
    drag_ = EditCommand{};
    std::vector<ParamChange> moved;
    const app::Engine::AuthoredScope authored(engine);
    for (ParamChange& change : command.params) {
        change.after = baseComponents(engine, change.path);
        if (change.after.size() != change.before.size()) {
            continue;
        }
        if (change.after != change.before) {
            moved.push_back(std::move(change));
        }
    }
    command.params = std::move(moved);
    // A drag that ended where it started is not an edit. Recording it would put a no-op on the
    // stack that an artist then has to press undo twice to get past.
    push(std::move(command));
}

void EditHistory::cancelDrag(app::Engine& engine) {
    if (!dragging_) {
        return;
    }
    dragging_ = false;
    EditCommand command = std::move(drag_);
    drag_ = EditCommand{};
    for (const ParamChange& change : command.params) {
        static_cast<void>(setBaseComponents(engine, change.path, change.before));
    }
}

} // namespace avgen::ui
