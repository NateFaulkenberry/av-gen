#include "ai/transaction.hpp"

#include "app/engine.hpp"
#include "control/control_map.hpp"
#include "seq/sequence.hpp"
#include "scene/composition.hpp"
#include "core/hash.hpp"
#include "core/log.hpp"
#include "params/serialization.hpp"

#include <algorithm>
#include <chrono>
#include <map>

namespace avgen::ai {
namespace {

double nowSeconds() {
    using clock = std::chrono::steady_clock;
    static const clock::time_point origin = clock::now();
    return std::chrono::duration<double>(clock::now() - origin).count();
}

} // namespace

nlohmann::json ProjectSnapshot::describe() const {
    nlohmann::json j;
    const nlohmann::json& doc = *document;
    j["id"] = id;
    j["label"] = label;
    j["createdAt"] = createdAt;
    if (const auto p = doc.find("parameters"); p != doc.end() && p->is_object()) {
        j["parameters"] = p->size();
    }
    if (const auto r = doc.find("routes"); r != doc.end() && r->is_array()) {
        j["routes"] = r->size();
    }
    if (const auto t = doc.find("timeline"); t != doc.end() && t->is_object()) {
        if (const auto tracks = t->find("tracks"); tracks != t->end() && tracks->is_array()) {
            j["timelineTracks"] = tracks->size();
        }
    }
    return j;
}

// ---- capture / apply --------------------------------------------------------------------------

nlohmann::json SnapshotStore::captureDocument(const app::Engine& engine) {
    // The source rack is in the snapshot since ADR-2397 (`projectBlocks.sources`, restored by `setSourcesDocument`).
    auto& mutableEngine = const_cast<app::Engine&>(engine); // NOLINT: the accessors below are non-const
    // A held key is somebody playing: no restore should bring its value back.
    const params::RunWrites::Authored keys(mutableEngine.keyWrites(), mutableEngine.params(),
                                           params::RunWrites::Authored::KeysOnly{});
    // ADR-3276: a restore builds the scene again and its scenarios play again from their start.
    std::optional<scene::Composition::AuthoredValues> authored;
    if (const scene::Composition* comp = mutableEngine.composition(); comp != nullptr) {
        authored.emplace(*comp);
    }
    nlohmann::json doc = params::saveProject(mutableEngine.params(), mutableEngine.modulator(),
                                             nullptr, &mutableEngine.presets());
    doc["timeline"] = mutableEngine.timeline().toJson();
    if (nlohmann::json held = mutableEngine.heldByThePiece(); !held.empty()) {
        doc["heldByThePiece"] = std::move(held);
    }
    // The scene graph, and the piece. Both are project state the assistant can now *create* things
    // in -- a node, an entity, a field, a shot, an overlay -- and a transaction that covered only
    // the parameter half would have rolled back a tool's numbers while leaving the object it made
    // standing in the scene. Captured as documents rather than as edits because the composition
    // already knows how to describe itself exactly, and a partial description is how a rollback
    // quietly loses something.
    if (const scene::Composition* comp = mutableEngine.composition(); comp != nullptr) {
        doc["composition"] = comp->toJson();
    }
    if (mutableEngine.hasSequence()) {
        doc["sequence"] = mutableEngine.sequence().toJson();
    }
    // ADR-2397: the project blocks `document.patch {project}` writes that the documents above do not carry -- the live
    // block, the feeds, the stems, the audio arrangement, the transport's tempo, the render and path-trace settings, the
    // director's shot spans and the source rack. Each by the writer the save uses. (The effects ride with the
    // composition and the sequence with its own key.) A null is a block the project does not have.
    nlohmann::json blocks = nlohmann::json::object();
    for (const std::string_view key : app::Engine::patchableProjectBlocks()) {
        if (key != "effects" && key != "sequence") {
            blocks[std::string(key)] = mutableEngine.projectBlock(key);
        }
    }
    for (const std::string_view key : app::Engine::snapshotOnlyProjectBlocks()) { // ADR-3186: the shader layers
        blocks[std::string(key)] = mutableEngine.projectBlock(key);
    }
    doc["projectBlocks"] = std::move(blocks);
    return doc;
}

Result<void> SnapshotStore::applyDocument(app::Engine& engine, const nlohmann::json& doc,
                                          std::vector<std::string>* keptDirection) {
    const app::Engine::SceneEditScope sceneEdit(engine); // ADR-3276: a scene put back after a save is an edit again
    if (auto r = params::loadProject(doc, engine.params(), engine.modulator(), nullptr,
                                     &engine.presets());
        !r) {
        return r;
    }
    if (const auto timeline = doc.find("timeline"); timeline != doc.end()) {
        if (auto r = engine.timeline().fromJson(*timeline); !r) {
            return r;
        }
    } else {
        engine.timeline().clear();
    }
    // The scene graph goes back *before* the parameters are rebound, because rebuilding a
    // composition destroys and recreates every parameter it owns: binding first and rebuilding
    // second would leave every route and track pointing at freed parameters.
    if (const auto composition = doc.find("composition"); composition != doc.end()) {
        if (auto r = engine.setCompositionJson(engine.sceneFromHistory(*composition)); !r) {
            return r;
        }
        engine.settleRereadScene(); // ADR-3242: the characters stay where the playhead has them
        // The composition's own parameters exist again but hold the values the *document* gave
        // them, not the ones the snapshot recorded, so the parameter half is applied a second time
        // over the top. Cheap, and it is the difference between restoring a scene and restoring a
        // scene with the wrong numbers in it.
        if (auto r = params::loadProject(doc, engine.params(), engine.modulator(), nullptr,
                                         &engine.presets());
            !r) {
            return r;
        }
    }
    // ADR-2397: the blocks that differ, through the one table (all or nothing), before the sequence installs: a bake
    // can name what a block registers.
    if (const auto blocks = doc.find("projectBlocks"); blocks != doc.end() && blocks->is_object()) {
        std::map<std::string, nlohmann::json> differing;
        for (const auto& [key, value] : blocks->items()) {
            if (engine.projectBlock(key) != value) {
                differing.emplace(key, value);
            }
        }
        // ADR-3320: nor the MIDI mappings the person made since.
        if (const auto midi = differing.find("midiMappings"); midi != differing.end()) {
            midi->second = control::keepPersonsMidiMappings(engine.projectBlock("midiMappings"), midi->second);
        }
        std::vector<params::DirectionField> kept;
        // ADR-3203: a restore or a rollback is an agent's route, and it must never remove the person's text: a field that
        // is the person's now and differs from the snapshot stays as it is; every other field goes back.
        if (const auto direction = differing.find("creativeDirection"); direction != differing.end()) {
            auto snapshot = params::CreativeDirection::fromJson(direction->second);
            if (snapshot) {
                const auto guarded = params::CreativeDirection::restoreKeepingPerson(engine.creativeDirection(), *snapshot,
                                                                                    &kept);
                if (keptDirection != nullptr) {
                    for (const params::DirectionField f : kept) {
                        keptDirection->emplace_back(params::directionKey(f));
                    }
                }
                if (guarded == engine.creativeDirection()) {
                    differing.erase(direction);
                } else {
                    direction->second = guarded.toJson();
                }
            }
        }
        if (!differing.empty()) {
            if (auto r = engine.applyProjectBlocks(differing); !r) {
                return r;
            }
            // A source the rack gained back registers its parameters at their defaults: the snapshot's values, again.
            if (auto r = params::loadProject(doc, engine.params(), engine.modulator(), nullptr, &engine.presets()); !r) {
                return r;
            }
        }
    }
    if (const auto sequence = doc.find("sequence"); sequence != doc.end()) {
        auto piece = seq::Sequence::fromJson(*sequence);
        if (!piece) {
            return std::unexpected(piece.error());
        }
        if (auto r = engine.setSequence(std::move(*piece)); !r) {
            return std::unexpected(r.error());
        }
    } else if (engine.hasSequence()) {
        engine.clearSequence();
    }
    // Routes and tracks hold raw parameter pointers; after a load they name paths again and have
    // to be resolved. Skipping this is the exact failure ADR-019 hit once already -- a loadProject
    // that destroyed the routes it had just installed.
    engine.rebind();
    engine.modulator().resetState();
    engine.setHeldByThePiece(doc.value("heldByThePiece", nlohmann::json::object()));
    return {};
}

std::vector<std::string> SnapshotStore::changedParameters(const nlohmann::json& before,
                                                          const nlohmann::json& after) {
    std::vector<std::string> changed;
    const auto beforeParams = before.find("parameters");
    const auto afterParams = after.find("parameters");
    const bool haveBefore = beforeParams != before.end() && beforeParams->is_object();
    const bool haveAfter = afterParams != after.end() && afterParams->is_object();
    if (!haveAfter) {
        return changed;
    }
    for (const auto& [path, value] : afterParams->items()) {
        if (!haveBefore || !beforeParams->contains(path) || beforeParams->at(path) != value) {
            changed.push_back(path);
        }
    }
    if (haveBefore) {
        for (const auto& [path, value] : beforeParams->items()) {
            if (!afterParams->contains(path)) {
                changed.push_back(path);
            }
        }
    }
    std::sort(changed.begin(), changed.end());
    changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
    return changed;
}

namespace {

const nlohmann::json& member(const nlohmann::json& doc, const char* key) {
    static const nlohmann::json none;
    const auto it = doc.find(key);
    return it == doc.end() ? none : *it;
}

// Each route under its identity: source, target and component, with a counter when several share them.
std::map<std::string, nlohmann::json> routesByIdentity(const nlohmann::json& routes) {
    std::map<std::string, nlohmann::json> out;
    if (!routes.is_array()) {
        return out;
    }
    std::map<std::string, int> seen;
    for (const nlohmann::json& r : routes) {
        if (!r.is_object()) {
            continue;
        }
        const std::string base = r.value("source", std::string{}) + "\x1f" + r.value("target", std::string{}) + "\x1f" +
                                 std::to_string(r.value("component", -1));
        out[base + "\x1f" + std::to_string(seen[base]++)] = r;
    }
    return out;
}

nlohmann::json routeId(const nlohmann::json& r) {
    return nlohmann::json{{"source", r.value("source", std::string{})},
                          {"target", r.value("target", std::string{})},
                          {"component", r.value("component", -1)}};
}

std::map<std::string, nlohmann::json> nodesByName(const nlohmann::json& composition) {
    std::map<std::string, nlohmann::json> out;
    if (!composition.is_object()) {
        return out;
    }
    const nlohmann::json& nodes = member(composition, "nodes");
    if (!nodes.is_array()) {
        return out;
    }
    for (const nlohmann::json& n : nodes) {
        if (n.is_object() && n.contains("name") && n["name"].is_string()) {
            out[n["name"].get<std::string>()] = n;
        }
    }
    return out;
}

template <typename Map, typename Key>
void diffMaps(const Map& before, const Map& after,
              const Key& key, nlohmann::json& added, nlohmann::json& removed, nlohmann::json& changed) {
    for (const auto& [k, v] : after) {
        const auto it = before.find(k);
        if (it == before.end()) {
            added.push_back(key(k, v));
        } else if (it->second != v) {
            changed.push_back(key(k, v));
        }
    }
    for (const auto& [k, v] : before) {
        if (!after.contains(k)) {
            removed.push_back(key(k, v));
        }
    }
}

} // namespace

nlohmann::json SnapshotStore::affected(const nlohmann::json& before, const nlohmann::json& after) {
    nlohmann::json domains = nlohmann::json::array();
    for (const char* key : {"parameters", "routes", "presets", "timeline", "composition", "sequence"}) {
        if (member(before, key) != member(after, key)) {
            domains.push_back(key);
        }
    }
    nlohmann::json parameters{{"changed", nlohmann::json::array()},
                              {"added", nlohmann::json::array()},
                              {"removed", nlohmann::json::array()}};
    {
        const nlohmann::json& b = member(before, "parameters");
        const nlohmann::json& a = member(after, "parameters");
        static const nlohmann::json::object_t none;
        const auto& was = b.is_object() ? b.get_ref<const nlohmann::json::object_t&>() : none;
        const auto& is = a.is_object() ? a.get_ref<const nlohmann::json::object_t&>() : none;
        diffMaps(was, is, [](const std::string& k, const nlohmann::json&) { return nlohmann::json(k); },
                 parameters["added"], parameters["removed"], parameters["changed"]);
    }
    // ADR-2771: the reading of each parameter that changed, before and after, so what a request left behind can be said
    // in values ("camera/orbitSpeed 0 -> 0.314") and not only by name. Capped: a sweep that moves hundreds of values
    // still names every path in `parameters`, and the first 200 here.
    nlohmann::json values = nlohmann::json::array();
    {
        const nlohmann::json& b = member(before, "parameters");
        const nlohmann::json& a = member(after, "parameters");
        for (const auto& path : parameters["changed"]) {
            if (values.size() >= 200) {
                break;
            }
            const std::string key = path.get<std::string>();
            values.push_back(nlohmann::json{{"target", key},
                                            {"before", b.is_object() && b.contains(key) ? b.at(key) : nlohmann::json()},
                                            {"after", a.is_object() && a.contains(key) ? a.at(key) : nlohmann::json()}});
        }
    }
    nlohmann::json routes{{"added", nlohmann::json::array()},
                          {"removed", nlohmann::json::array()},
                          {"changed", nlohmann::json::array()}};
    diffMaps(routesByIdentity(member(before, "routes")), routesByIdentity(member(after, "routes")),
             [](const std::string&, const nlohmann::json& r) { return routeId(r); }, routes["added"], routes["removed"],
             routes["changed"]);
    nlohmann::json nodes{{"added", nlohmann::json::array()},
                         {"removed", nlohmann::json::array()},
                         {"changed", nlohmann::json::array()}};
    diffMaps(nodesByName(member(before, "composition")), nodesByName(member(after, "composition")),
             [](const std::string& k, const nlohmann::json&) { return nlohmann::json(k); }, nodes["added"],
             nodes["removed"], nodes["changed"]);
    const auto hashOf = [](const nlohmann::json& doc) {
        return doc.is_null() ? nlohmann::json(nullptr) : nlohmann::json("sha256:" + sha256Hex(doc.dump()));
    };
    return nlohmann::json{{"domains", std::move(domains)},
                          {"parameters", std::move(parameters)},
                          {"values", std::move(values)},
                          {"routes", std::move(routes)},
                          {"nodes", std::move(nodes)},
                          {"scene",
                           {{"hashBefore", hashOf(member(before, "composition"))},
                            {"hashAfter", hashOf(member(after, "composition"))}}}};
}

const ProjectSnapshot& SnapshotStore::capture(const app::Engine& engine, std::string label) {
    ProjectSnapshot snapshot;
    snapshot.id = fmt::format("snap-{}", nextId_++);
    snapshot.label = std::move(label);
    snapshot.createdAt = nowSeconds();
    snapshot.document = std::make_shared<const nlohmann::json>(captureDocument(engine));
    snapshots_.push_back(std::move(snapshot));
    if (capacity_ > 0 && snapshots_.size() > capacity_) {
        freeing_ = std::async(std::launch::async, [last = std::move(snapshots_.front())]() mutable { last = {}; });
        snapshots_.erase(snapshots_.begin());
    }
    return snapshots_.back();
}

const ProjectSnapshot* SnapshotStore::find(std::string_view id) const {
    const auto it = std::find_if(snapshots_.begin(), snapshots_.end(),
                                 [&](const ProjectSnapshot& s) { return s.id == id; });
    return it == snapshots_.end() ? nullptr : &*it;
}

Result<void> SnapshotStore::restore(app::Engine& engine, std::string_view id, std::vector<std::string>* keptDirection) {
    const ProjectSnapshot* snapshot = find(id);
    if (snapshot == nullptr) {
        return fail("no snapshot '{}'", id);
    }
    const std::shared_ptr<const nlohmann::json> document = snapshot->document; // held: applying may take another snapshot
    return applyDocument(engine, *document, keptDirection);
}

// ---- the snapshot-backed sink ------------------------------------------------------------------

void SnapshotTransactionSink::begin(const std::string& label) {
    if (engine_ == nullptr || store_ == nullptr) {
        return;
    }
    openId_ = store_->capture(*engine_, label).id;
    log::info("ai: transaction '{}' opened ({})", label, openId_);
}

void SnapshotTransactionSink::beginValues(const std::string& label, const std::vector<std::string>& paths) {
    if (engine_ == nullptr) {
        return;
    }
    // ADR-2409: no document capture, no snapshot id: a few hundred bytes for the named parameters.
    openId_.clear();
    valuesBefore_.clear();
    const params::RunWrites::Authored keys(engine_->keyWrites(), engine_->params(), params::RunWrites::Authored::KeysOnly{});
    for (const std::string& path : paths) {
        if (const params::IParameter* p = engine_->params().find(path); p != nullptr) {
            std::vector<float> components(p->componentCount());
            for (std::size_t i = 0; i < components.size(); ++i) {
                components[i] = p->baseComponent(i);
            }
            valuesBefore_[path] = std::move(components);
        }
    }
    log::info("ai: values transaction '{}' opened ({} parameter(s))", label, valuesBefore_.size());
}

std::shared_ptr<const nlohmann::json> SnapshotTransactionSink::sceneAtBegin() const {
    const ProjectSnapshot* snapshot = store_ != nullptr && !openId_.empty() ? store_->find(openId_) : nullptr;
    if (snapshot == nullptr) {
        return nullptr;
    }
    const auto scene = snapshot->document->find("composition");
    return scene == snapshot->document->end() ? nullptr : std::shared_ptr<const nlohmann::json>(snapshot->document, &*scene);
}

void SnapshotTransactionSink::commit(const std::string& label) {
    valuesBefore_.clear();
    // Nothing to do but let go of the rollback point: the changes are already in the engine, and
    // the snapshot stays in the store so `project.restore_snapshot` can still reach it.
    log::info("ai: transaction '{}' committed (rollback point {})", label,
              openId_.empty() ? "none" : openId_);
    openId_.clear();
}

void SnapshotTransactionSink::abort() {
    if (engine_ != nullptr && !valuesBefore_.empty()) {
        for (const auto& [path, components] : valuesBefore_) {
            if (params::IParameter* p = engine_->params().find(path); p != nullptr) {
                for (std::size_t i = 0; i < components.size() && i < p->componentCount(); ++i) {
                    p->setBaseComponent(i, components[i]);
                }
            }
        }
        log::info("ai: rolled back {} value(s)", valuesBefore_.size());
        valuesBefore_.clear();
        return;
    }
    if (engine_ == nullptr || store_ == nullptr || openId_.empty()) {
        return;
    }
    if (auto r = store_->restore(*engine_, openId_); !r) {
        // The one case where the project can be left partially modified. Say so loudly rather than
        // silently: the snapshot is still in the store and can be restored by hand.
        log::error("ai: rollback to {} failed: {}", openId_, r.error().message);
    } else {
        log::info("ai: rolled back to {}", openId_);
    }
    openId_.clear();
}

// ---- RAII ---------------------------------------------------------------------------------------

Transaction::Transaction(TransactionSink& sink, std::string label)
    : sink_(&sink), label_(std::move(label)) {
    sink_->begin(label_);
}

Transaction::Transaction(TransactionSink& sink, std::string label, const std::vector<std::string>& valuePaths)
    : sink_(&sink), label_(std::move(label)) {
    sink_->beginValues(label_, valuePaths);
}

Transaction::~Transaction() {
    if (open_) {
        sink_->abort();
    }
}

void Transaction::commit() {
    if (!open_) {
        return;
    }
    open_ = false;
    sink_->commit(label_);
}

void Transaction::rollback() {
    if (!open_) {
        return;
    }
    open_ = false;
    sink_->abort();
}

} // namespace avgen::ai
