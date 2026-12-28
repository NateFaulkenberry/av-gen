// ADR-3231/3232: what the contact detectors are told about a Composition (scene/composition.hpp) -- what moves, what
// stays, where the ground is -- and the one place a step of it is recorded, for a play and for a seek alike.

#include "contact/recorder.hpp"
#include "contact/surface_name.hpp"
#include "core/log.hpp"
#include "entity/obstacles.hpp"
#include "scene/composition.hpp"
#include "scene/procedural_detail.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <deque>
#include <initializer_list>
#include <limits>
#include <set>

namespace avgen::scene {

namespace {

using contact::Growth;

std::string stemOf(const std::filesystem::path& path) { return path.stem().string(); }

struct Box {
    glm::vec3 lo{std::numeric_limits<float>::max()};
    glm::vec3 hi{std::numeric_limits<float>::lowest()};
    [[nodiscard]] bool valid() const { return hi.x >= lo.x; }
    void grow(const glm::mat4& m, const glm::vec3& a, const glm::vec3& b) {
        for (int k = 0; k < 8; ++k) {
            const glm::vec3 p(m * glm::vec4((k & 1) != 0 ? b.x : a.x, (k & 2) != 0 ? b.y : a.y, (k & 4) != 0 ? b.z : a.z, 1.0f));
            lo = glm::min(lo, p);
            hi = glm::max(hi, p);
        }
    }
    [[nodiscard]] glm::vec3 size() const { return hi - lo; }
};

// A field of grass modelled as one sheet is ground, whatever it is called.
bool isSheet(const Box& box) {
    const glm::vec3 s = box.size();
    const float across = std::max(s.x, s.z);
    return across > 6.0f && s.y < 0.3f * across;
}

// Enough of a model to tell it from another of its size: how much there is of it, and a thousand of its corners.
std::uint64_t shapeOf(const MeshData& mesh) {
    std::uint64_t h = 1469598103934665603ull;
    const auto mix = [&h](std::uint64_t v) {
        h = (h ^ v) * 1099511628211ull;
        h ^= h >> 29;
    };
    mix(mesh.vertices.size());
    mix(mesh.indices.size());
    for (std::size_t i = 0; i < mesh.vertices.size(); i += std::max<std::size_t>(mesh.vertices.size() / 1024, 1)) {
        for (int k = 0; k < 3; ++k) {
            mix(std::bit_cast<std::uint32_t>(mesh.vertices[i].position[k]));
        }
    }
    return h;
}

contact::Plant plantIn(const Box& box, std::uint32_t kind, std::int32_t instance) {
    const glm::vec3 s = box.size();
    contact::Plant p;
    p.root = glm::vec3(0.5f * (box.lo.x + box.hi.x), box.lo.y, 0.5f * (box.lo.z + box.hi.z));
    p.height = s.y;
    p.radius = contact::plantReach(s.y, 0.25f * (s.x + s.z));
    p.spread = 0.25f * (s.x + s.z);
    p.kind = kind;
    p.instance = instance;
    return p;
}

// "node/fern_012" -> "fern_012": what the model calls this part of itself.
std::string_view partOfModel(const std::string& name) {
    const std::size_t slash = name.rfind('/');
    return slash == std::string::npos ? std::string_view(name) : std::string_view(name).substr(slash + 1);
}

Growth growthFromTags(const CompositionNode& node) {
    for (const std::string& tag : node.tags) {
        if (tag == "plant") {
            return Growth::Plant;
        }
        if (tag == "solid") {
            return Growth::Solid;
        }
    }
    return Growth::Unknown;
}

Growth growthOf(const CompositionNode& node, const std::filesystem::path& asset) {
    if (const Growth tagged = growthFromTags(node); tagged != Growth::Unknown) {
        return tagged;
    }
    if (const Growth named = contact::growthFromName(node.name); named != Growth::Unknown) {
        return named;
    }
    return contact::growthFromName(stemOf(asset));
}

} // namespace

void Composition::setContactRecording(bool on) {
    if (on == contactsWanted_) {
        return;
    }
    contactsWanted_ = on;
    contacts_ = on ? std::make_unique<contact::Recorder>() : nullptr;
    contactSlots_.clear();
    contactKey_ = 0;
    contactsStale_ = true;
}

void Composition::setPlannedContacts(std::vector<contact::Plan> plans) {
    if (plans == plannedContacts_) {
        return; // the same plans on other key tracks: `carryTracksEdited` notices
    }
    plannedContacts_ = std::move(plans);
    plansCarry_ = std::any_of(plannedContacts_.begin(), plannedContacts_.end(), [](const contact::Plan& p) { return p.carry.is; });
    contactsStale_ = true; // another list is another log, and no checkpoint of the old one fits it
}

void Composition::setContactResponses(bool on) {
    if (on == contactResponses_) {
        return;
    }
    contactResponses_ = on;
    contactsStale_ = true;
}

namespace {

// Every parameter at what was authored, for as long as this lives, and then as it was: what the timeline and the routes
// make of a frame must not be what the world is set up from, or a play and a scrub would set it up differently.
class AsAuthored {
public:
    explicit AsAuthored(params::ParameterSet* params) : params_(params) {
        if (params_ == nullptr) {
            return;
        }
        for (params::IParameter* p : params_->ordered()) {
            for (std::size_t i = 0; i < p->componentCount(); ++i) {
                if (p->finalComponent(i) != p->baseComponent(i)) {
                    held_.push_back({p, i, p->finalComponent(i)});
                }
            }
        }
        for (const Held& h : held_) {
            h.param->resetFinal();
        }
    }
    ~AsAuthored() {
        for (const Held& h : held_) {
            h.param->setFinalComponent(h.component, h.value);
        }
    }
    AsAuthored(const AsAuthored&) = delete;
    AsAuthored& operator=(const AsAuthored&) = delete;

private:
    struct Held {
        params::IParameter* param;
        std::size_t component;
        float value;
    };
    params::ParameterSet* params_;
    std::vector<Held> held_;
};

} // namespace

void Composition::holdContacts(bool on) {
    if (std::exchange(contactsHeld_, on) && !on) {
        placeEditsRest_ = 1000; // what was moved meanwhile is looked at in the next frame
    }
}

void Composition::prepareContacts() {
    if (contactsHeld_ && contactsSettled_ && !contactsStale_ && contacts_ != nullptr) {
        return; // a jump or a loop during a show: with the things where they were
    }
    const AsAuthored authored(params_);
    contactsStale_ = contactsStale_ || carryTracksEdited();
    if (contactsStale_) { // the scene was made again, which counts as edits and is no drag: the next edit is looked at at once
        placeEditsLast_ = placeEdits_->load(std::memory_order_relaxed);
        placeEditsRest_ = 1000;
    }
    if (contacts_ == nullptr) {
        if (!contactsWanted_ && !contactResponses_ && !plansCarry_) {
            contactsStale_ = false;
            contactsMatter_ = false;
            return;
        }
        contacts_ = std::make_unique<contact::Recorder>();
        contactKey_ = 0;
        contactsStale_ = true;
    }
    refreshContacts();
    if (!contactsWanted_ && !(contactResponses_ && contactsRespond_)) {
        contacts_.reset();
        contactSlots_.clear();
        contactBodies_.clear();
    }
    placeEditsSetUp_ = placeEdits_->load(std::memory_order_relaxed);
    ++contactSetUps_;
}

// At every registration, so a parameter that is made again counts like the one before it.
void Composition::countPlaceEdits(CompositionNode& node) {
    for (params::IParameter* p : std::initializer_list<params::IParameter*>{node.positionParam, node.rotationParam, node.scaleParam, node.visibleParam}) {
        p->countEdits(placeEdits_);
    }
    const std::string& prefix = node.proceduralParams.prefix;
    for (params::IParameter* p : node.proceduralParams.all) {
        const std::string_view path = std::string_view(p->path()).substr(std::min(prefix.size(), p->path().size()));
        if (!path.starts_with("material/") && !path.starts_with("toon/") && !path.starts_with("wire/")) { // looks
            p->countEdits(placeEdits_);
        }
    }
    for (params::IParameter* p : node.splineParams.all) { // what copies lie along
        p->countEdits(placeEdits_);
    }
    placeEdits_->fetch_add(1, std::memory_order_relaxed);
}

bool Composition::placesEdited() {
    constexpr int kRest = 12; // frames: setting the contacts up is dear, and a fader's messages do not come in every frame
    const std::uint64_t edits = placeEdits_->load(std::memory_order_relaxed);
    if (std::exchange(placeEditsLast_, edits) != edits) {
        return std::exchange(placeEditsRest_, 0) >= kRest && contactsMatter_ && !contactsHeld_;
    }
    placeEditsRest_ = std::min(placeEditsRest_ + 1, 1000);
    return contactsMatter_ && !contactsHeld_ && edits != placeEditsSetUp_ && placeEditsRest_ >= kRest;
}

const contact::Recorder* Composition::contacts() const { return contacts_.get(); }

void Composition::setContactMeasuring(bool on) {
    contactMeasuring_ = on;
    drawnFeet_.clear();
}

contact::CrowdTally Composition::tallyCrowd(double seconds, const std::function<bool()>& cancelled) {
    if (crowd_.empty()) {
        return {};
    }
    refreshContacts(); // the plants
    syncCrowdInputs();
    syncCrowdFeet();
    static const contact::PlantField none;
    return contact::tallyCrowd(crowd_, crowdMembers(), contacts_ != nullptr ? contacts_->plants() : none, seconds, cancelled);
}

// What each rig of the scene moves.
static std::vector<std::vector<const MeshData*>> skinsOf(const Scene& scene) {
    std::vector<std::vector<const MeshData*>> out(scene.rigs.size());
    for (const Entity& e : scene.entities) {
        if (e.rig < out.size() && e.mesh < scene.meshes.size() && scene.meshes[e.mesh].skinned()) {
            out[e.rig].push_back(&scene.meshes[e.mesh]);
        }
    }
    return out;
}

std::vector<contact::CrowdMember> Composition::crowdMembers() const {
    std::vector<contact::CrowdMember> members;
    members.reserve(crowd_.size());
    const std::vector<std::vector<const MeshData*>> skins = skinsOf(scene_);
    for (const crowd::AgentInit& a : crowd_.agents()) {
        contact::CrowdMember& m = members.emplace_back();
        const CompositionNode* const node = findNode(a.node);
        if (node == nullptr) {
            continue;
        }
        m.scale = std::abs(nodeWorldTransform(*node).scale.y);
        if (!node->rigs.empty() && node->rigs.front() < scene_.rigs.size() && scene_.rigs[node->rigs.front()].skeleton.valid()) {
            const SkinnedRig& rig = scene_.rigs[node->rigs.front()];
            m.skeleton = &rig.skeleton;
            m.clips = &rig.clips.get();
            m.contacts = &rig.clipContacts;
            m.skins = skins[node->rigs.front()];
        }
    }
    return members;
}

bool Composition::AnimationSink::playing(const SkinnedRig& rig, contact::Playing& out) const {
    if (!entity_.desc().proceduralMotion || !chainBuilt_ || entity_.motionMemory().generation == 0) {
        return false;
    }
    const entity::MotionMemory& memory = entity_.motionMemory();
    const auto provider = static_cast<std::size_t>(std::max(memory.provider, 0));
    const bool matched = matchAsset_ != nullptr && provider == 0;
    out.rate = std::max(entity_.motionChainResult().result.playbackRate, 1e-3f);
    out.played = std::numeric_limits<float>::max(); // what a body walks and idles by goes round
    out.settled = !memory.blending();
    if (matched) {
        const MotionDatabase& db = matchAsset_->db;
        if (memory.selection >= db.sampleClip.size()) {
            return false;
        }
        out.clips = &matchAsset_->pack.animation;
        out.clip = db.sampleClip[memory.selection];
        out.time = memory.localTime;
        out.contacts = nullptr;
        return out.clip < out.clips->size();
    }
    if (memory.selection >= rig.clips.size()) {
        return false;
    }
    out.clips = &rig.clips.get();
    out.clip = memory.selection;
    out.time = rig.clips[out.clip].start + memory.localTime;
    return true;
}

// What moves: every body the simulation drives, every rigged node, and every model a timeline track moves. A crowd's
// people are not among them: they are counted where they are asked about (contact/crowd_tally.hpp).
bool Composition::shownForContacts(const CompositionNode& node, const world::HistoryAutomation* automation, double now,
                                   const CompositionNode* within) const {
    const CompositionNode* n = &node;
    for (std::size_t guard = 0; n != nullptr && n != within && guard <= nodes_.size(); ++guard) {
        float own = (n->visibleParam != nullptr ? n->visibleParam->value() : n->visible) ? 1.0f : 0.0f;
        glm::vec3 shown(own);
        if (automation != nullptr && n->visibleParam != nullptr && automation->transformAt(*n->visibleParam, now, shown)) {
            own = shown.x;
        }
        if (own < 0.5f) {
            return false;
        }
        // As small as a size can be set is what a size of 0 comes to: it is not there.
        glm::vec3 size = n->scaleParam != nullptr ? n->scaleParam->value() : n->transform.scale;
        glm::vec3 least(0.0f);
        if (n->scaleParam != nullptr) {
            if (automation != nullptr) {
                (void)automation->transformAt(*n->scaleParam, now, size);
            }
            least = {n->scaleParam->hardMin(0), n->scaleParam->hardMin(1), n->scaleParam->hardMin(2)};
        }
        if (glm::all(glm::lessThanEqual(size, least))) {
            return false;
        }
        n = n->parent.empty() ? nullptr : findNode(n->parent);
    }
    return true;
}

void Composition::refreshContacts() {
    if (contacts_ == nullptr) {
        return;
    }
    // ADR-3260: what floats is set up where it rests, the same whatever second it is.
    struct AtRest {
        bool& is;
        explicit AtRest(bool& rests) : is(rests) { is = true; }
        ~AtRest() { is = false; }
        AtRest(const AtRest&) = delete;
        AtRest& operator=(const AtRest&) = delete;
    } const atRest(bobsRest_);
    const world::HistoryAutomation* const automation = historyBank_ != nullptr ? historyBank_->automation() : nullptr;
    std::set<std::string_view> crowd;
    for (const crowd::AgentInit& a : crowd_.agents()) {
        crowd.insert(a.node);
    }
    std::set<std::string_view> staged;
    for (const stage::ActorDesc& a : stagingDesc_.actors) {
        staged.insert(a.driven());
    }
    for (const Performer& p : performers_) {
        staged.insert(p.entity);
    }
    const Transform root = rootFold();

    std::set<std::string_view> carried; // ADR-3254
    for (const contact::Plan& p : plannedContacts_) {
        if (p.carry.is) {
            carried.insert(p.with.node);
        }
    }

    // ---- which nodes move ----
    std::vector<const AnimationSink*> sinkOf(nodes_.size(), nullptr);
    std::vector<std::uint8_t> moves(nodes_.size(), 0);
    std::vector<int> parentOf(nodes_.size(), -1);
    const auto indexOf = [&](std::string_view name) {
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            if (nodes_[i]->name == name) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        const CompositionNode& node = *nodes_[i];
        parentOf[i] = node.parent.empty() ? -1 : indexOf(node.parent);
        for (const auto& sink : animationSinks_) {
            if (sink->nodeName() == node.name) {
                sinkOf[i] = sink.get();
                const entity::EntityDesc& d = sink->entity().desc();
                moves[i] = !d.behaviors.empty() || !d.actions.empty() || !d.schedule.entries.empty() ||
                                   staged.contains(d.name) || !directives_.empty()
                               ? 1
                               : 0;
                break;
            }
        }
        glm::vec3 delta(0.0f);
        if (automation != nullptr &&
            ((node.positionParam != nullptr && automation->transformOfBase(*node.positionParam, 0.0, delta)) ||
             (node.rotationParam != nullptr && automation->transformOfBase(*node.rotationParam, 0.0, delta)) ||
             (node.scaleParam != nullptr && automation->transformOfBase(*node.scaleParam, 0.0, delta)))) {
            moves[i] = 1;
        }
        if (carried.contains(node.name)) {
            moves[i] = 1;
        }
    }
    const auto movingRoot = [&](std::size_t i) { // the nearest of itself and its ancestors that moves, or -1
        int at = static_cast<int>(i);
        for (std::size_t guard = 0; at >= 0 && guard <= nodes_.size(); ++guard) {
            if (moves[static_cast<std::size_t>(at)] != 0) {
                return at;
            }
            at = parentOf[static_cast<std::size_t>(at)];
        }
        return -1;
    };

    // ---- what stays, but floats (ADR-3260) ----
    std::vector<std::vector<DriftTerm>> drifts;
    std::vector<contact::Floating> floats;
    std::map<const CompositionNode*, std::uint32_t> driftOfNode;
    const auto floating = [&](std::size_t i) -> contact::Floating {
        const auto known = [&](const std::string& bob) {
            return std::find_if(clouds_.bobs.begin(), clouds_.bobs.end(), [&](const CloudBob& b) { return b.name == bob; });
        };
        int first = static_cast<int>(i);
        for (std::size_t guard = 0; first >= 0 && guard <= nodes_.size(); ++guard) {
            const CompositionNode& n = *nodes_[static_cast<std::size_t>(first)];
            if (!n.bob.empty() && known(n.bob) != clouds_.bobs.end()) {
                break;
            }
            first = parentOf[static_cast<std::size_t>(first)];
        }
        if (first < 0 || nodes_[i]->kind == NodeKind::Terrain || movingRoot(i) >= 0) {
            return {};
        }
        const auto [at, fresh] = driftOfNode.try_emplace(nodes_[static_cast<std::size_t>(first)].get(), static_cast<std::uint32_t>(drifts.size() + 1));
        if (!fresh) {
            return floats[at->second - 1];
        }
        contact::Floating& out = floats.emplace_back();
        std::vector<DriftTerm>& terms = drifts.emplace_back();
        out.drift = at->second;
        const auto print = [&](float v) { out.way = (out.way ^ std::bit_cast<std::uint32_t>(v)) * 0x9e3779b97f4a7c15ull + (out.way >> 29) + 1; };
        for (std::size_t guard = 0; first >= 0 && guard <= nodes_.size(); ++guard) {
            const CompositionNode& n = *nodes_[static_cast<std::size_t>(first)];
            first = parentOf[static_cast<std::size_t>(first)];
            const auto bob = known(n.bob);
            if (n.bob.empty() || bob == clouds_.bobs.end()) {
                continue;
            }
            DriftTerm& term = terms.emplace_back();
            term.bob = n.bob;
            term.by = glm::mat3((first >= 0 ? composed(root, nodeWorldTransform(*nodes_[static_cast<std::size_t>(first)])) : root).matrix());
            const glm::vec3 most = cloudBobReach(*bob);
            for (int c = 0; c < 3; ++c) {
                out.reach += glm::abs(term.by[c]) * most[c];
                print(term.by[c].x);
                print(term.by[c].y);
                print(term.by[c].z);
                print(bob->amplitude[c]);
            }
            print(bob->period);
            print(bob->phase);
            print(bob->liftMax);
        }
        return out;
    };

    // Feet that are planted ask what models they stand on (ADR-3236), whether their owner goes anywhere or not.
    const bool feet = std::any_of(nodes_.begin(), nodes_.end(), [&](const auto& node) {
        return std::any_of(node->rigs.begin(), node->rigs.end(), [&](RigId id) {
            if (id >= scene_.rigs.size()) {
                return false;
            }
            const auto& layers = scene_.rigs[id].layers.layers();
            return std::any_of(layers.begin(), layers.end(), [](const PoseLayer& l) {
                return l.kind == PoseLayerKind::Foot && l.drive == PoseLayerDrive::Ground;
            });
        });
    });
    const bool something = !crowd.empty() || feet || !plannedContacts_.empty() || windSetting_.wake.enabled || std::any_of(moves.begin(), moves.end(), [](std::uint8_t m) { return m != 0; });
    contactsMatter_ = something || contactsWanted_;
    if (!contactsMatter_) { // nobody to pass anything
        contactsRespond_ = false;
        contactsStale_ = false;
        return;
    }

    // What moves may come and go, and is asked again at every step; the parts it is made of and what stays are as they start.
    const auto shown = [&](std::size_t i) {
        const int mover = movingRoot(i);
        return shownForContacts(*nodes_[i], automation, 0.0, mover >= 0 ? nodes_[static_cast<std::size_t>(mover)].get() : nullptr);
    };

    // ---- has anything changed since the last time ----
    std::uint64_t h = 0x636F6E74616374ull;
    // Counts and versions are small numbers, which a plain xor-and-shift can cancel: 256 copies growing to 320
    // with their version one higher gave the key it had.
    const auto mix = [&h](std::uint64_t v) {
        h += v + 0x9e3779b97f4a7c15ull;
        h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9ull;
        h = (h ^ (h >> 27)) * 0x94d049bb133111ebull;
        h ^= h >> 31;
    };
    const auto mixVec = [&](const glm::vec3& v) {
        mix((static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(v.x)) << 32) | std::bit_cast<std::uint32_t>(v.y));
        mix(std::bit_cast<std::uint32_t>(v.z));
    };
    mix(nodes_.size());
    mix(scene_.meshVersion);
    mix(scene_.identity);
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        const CompositionNode& node = *nodes_[i];
        mix((static_cast<std::uint64_t>(moves[i]) << 1) | (shown(i) ? 1u : 0u));
        for (const std::string& tag : node.tags) {
            mix(std::hash<std::string>{}(tag));
        }
        if (movingRoot(i) < 0) {
            const Transform t = nodeWorldTransform(node);
            mixVec(t.position);
            mixVec(t.scale);
            mixVec({t.rotation.x, t.rotation.y, t.rotation.z});
            mix(floating(i).way);
        }
    }
    // Copies as authored. The scene's own are as the last frame shown left them, which is the same unless something
    // drives them; then they are worked out afresh.
    const GenerationContext making{&scene_.procedurals, &scene_.splines, 0};
    std::vector<const ProceduralGeometry*> copiesOf(scene_.procedurals.size());
    std::vector<std::uint8_t> drawn(scene_.procedurals.size());
    std::deque<ProceduralGeometry> made;
    for (std::size_t k = 0; k < scene_.procedurals.size(); ++k) {
        copiesOf[k] = &scene_.procedurals[k];
        drawn[k] = scene_.procedurals[k].visible ? 1 : 0;
    }
    for (std::size_t i = 0; i < nodes_.size() && i < ranges_.size(); ++i) {
        const CompositionNode& node = *nodes_[i];
        const NodeRange& range = ranges_[i];
        if (range.proceduralIndex < 0 || node.kind != NodeKind::Procedural) {
            continue;
        }
        const glm::mat4 world = composed(root, nodeWorldTransform(node)).matrix();
        for (std::size_t k = 0; k <= range.proceduralSubCount && k <= node.proceduralSubRest.size(); ++k) {
            const std::size_t at = static_cast<std::size_t>(range.proceduralIndex) + k;
            const ProceduralGeometry& rest = k == 0 ? node.proceduralRest : node.proceduralSubRest[k - 1];
            ProceduralGeometry pg = rest;
            applyProceduralParameterValues(node.proceduralParams, rest, pg);
            pg.distributionTransform = Transform::fromMatrix(world * pg.distributionTransform.matrix());
            const std::uint64_t shape = pg.contextualHash(making);
            mix(shape);
            if (at >= copiesOf.size()) {
                continue;
            }
            drawn[at] = pg.visible ? 1 : 0; // its node is asked with shown()
            mix(drawn[at]);
            if (shape != scene_.procedurals[at].builtHash) {
                made.push_back(std::move(pg));
                copiesOf[at] = &made.back();
            }
        }
    }
    for (const NodeRange& range : ranges_) {
        for (const NodeRange::EcologyLayerRun& run : range.ecologyLayers) {
            for (std::size_t k = run.first; k < run.first + run.count; ++k) {
                mix(scene_.procedurals[k].builtHash);
                mix(scene_.procedurals[k].instances.size());
            }
        }
    }
    for (const contact::SurfaceRule& surface : contactRules_.surfaces) {
        mix(std::hash<std::string>{}(surface.name));
        for (const contact::Names* names : {&surface.material, &surface.node, &surface.tag}) {
            mix(names->size());
            for (const std::string& name : *names) {
                mix(std::hash<std::string>{}(name));
            }
        }
    }
    for (const contact::Plan& p : plannedContacts_) {
        for (const contact::PlannedSide* side : {&p.who, &p.with}) {
            mix(std::hash<std::string>{}(side->node));
            mix(std::hash<std::string>{}(side->joint));
            mixVec(side->point);
        }
        mix((p.thing.is ? 1u : 0u) | (p.thing.placed ? 2u : 0u));
        mixVec(p.thing.normal);
        mix(static_cast<std::uint64_t>(static_cast<std::int64_t>(p.thing.instance)));
        mix(std::hash<std::string>{}(p.part));
        mix(std::bit_cast<std::uint64_t>(p.from));
        mix(std::bit_cast<std::uint64_t>(p.to));
        mix(p.exact ? 1u : 0u);
        if (p.carry.is) { // where both were authored decides what comes of it
            const contact::LettingGo& go = p.carry.release;
            mix(static_cast<std::uint64_t>(go.how) | (go.height ? 4u : 0u) | (go.spin ? 8u : 0u));
            mixVec(go.to);
            mixVec({go.height.value_or(0.0f), go.bounce, go.spin.value_or(0.0f)});
            for (const std::string* name : {&p.who.node, &p.with.node}) {
                for (int at = indexOf(*name); at >= 0; at = parentOf[static_cast<std::size_t>(at)]) {
                    const Transform t = nodeUncarriedTransform(*nodes_[static_cast<std::size_t>(at)]);
                    mixVec(t.position);
                    mixVec(t.scale);
                    mixVec({t.rotation.x, t.rotation.y, t.rotation.z});
                }
            }
        }
    }
    if (!contactsStale_ && h == contactKey_) {
        return;
    }
    contactKey_ = h;
    contactsStale_ = false;
    contactDrifts_ = drifts;
    driftByName_.clear();
    for (ProceduralGeometry& pg : made) {
        pg.rebuild(making);
    }

    for (Entity& entity : scene_.entities) {
        entity.press = {};
        entity.unmarked = false;
    }
    for (ProceduralGeometry& pg : scene_.procedurals) {
        pg.pressGive = 0.0f;
        pg.unmarked = false;
    }
    const auto takesNoMarks = [&](const NodeRange& range) { // ADR-3247
        for (std::size_t e = 0; e < range.entityCount; ++e) {
            scene_.entities[range.firstEntity + e].unmarked = true;
        }
        for (std::size_t k = 0; range.proceduralIndex >= 0 && k <= range.proceduralSubCount; ++k) {
            scene_.procedurals[static_cast<std::size_t>(range.proceduralIndex) + k].unmarked = true;
        }
    };

    // ---- the bodies ----
    std::vector<contact::Body> bodies;
    contactSlots_.clear();
    std::vector<Box> boxes(nodes_.size()); // a moving thing's, in its own space, its children's included
    std::vector<glm::mat4> inverseOf(nodes_.size(), glm::mat4(1.0f));
    contact::PlantField plants;
    contact::SolidMeshes solids;
    std::map<MeshId, std::uint32_t> meshOf;
    const Scene* const scene = &scene_;
    const std::vector<std::vector<const MeshData*>> skins = skinsOf(scene_);
    const auto solidMesh = [&](MeshId id) {
        if (const auto it = meshOf.find(id); it != meshOf.end()) {
            return it->second;
        }
        const auto [lo, hi] = scene_.meshBounds(id);
        const std::uint32_t made = solids.addMesh(
            [scene, id] {
                return id < scene->meshes.size() ? std::shared_ptr<const MeshData>(std::shared_ptr<const MeshData>{}, &scene->meshes[id])
                                                 : std::shared_ptr<const MeshData>{};
            },
            lo, hi, shapeOf(scene_.meshes[id]));
        meshOf.emplace(id, made);
        return made;
    };

    for (std::size_t i = 0; i < nodes_.size() && i < ranges_.size(); ++i) {
        CompositionNode& node = *nodes_[i];
        if (crowd.contains(node.name) || !node.animation.crowd.empty() || !shown(i)) {
            takesNoMarks(ranges_[i]);
            continue;
        }
        const RigId rig = node.rigs.empty() ? kInvalidRig : node.rigs.front();
        if (rig != kInvalidRig && rig < scene_.rigs.size() && scene_.rigs[rig].skeleton.valid()) {
            takesNoMarks(ranges_[i]);
            const SkinnedRig& r = scene_.rigs[rig];
            contact::Body body;
            body.name = sinkOf[i] != nullptr ? sinkOf[i]->entityName() : node.name;
            body.skeleton = &r.skeleton;
            body.skins = skins[rig];
            for (const ContactJoint& j : r.contactJoints) {
                if (r.skeleton.find(j.joint) >= 0) {
                    body.feet.push_back(j.joint);
                }
            }
            if (body.feet.empty()) {
                body.feet = contact::footJoints(r.skeleton);
            }
            bodies.push_back(std::move(body));
            contactSlots_.push_back({&node, sinkOf[i], rig});
            continue;
        }
        const NodeRange& range = ranges_[i];
        const int mover = movingRoot(i);
        const Growth nodeGrowth = growthOf(node, node.asset);
        if (mover >= 0 && nodeGrowth != Growth::Plant) {
            // Part of a moving thing: its box, in the space of whatever moves.
            takesNoMarks(range);
            const auto m = static_cast<std::size_t>(mover);
            // Worked out from what each node is to its parent, so that it is the same wherever the thing is just now.
            glm::mat4 local(1.0f);
            for (int at = static_cast<int>(i); at >= 0 && at != mover; at = parentOf[static_cast<std::size_t>(at)]) {
                local = nodeTransform(*nodes_[static_cast<std::size_t>(at)]).matrix() * local;
            }
            for (std::size_t e = 0; e < range.entityCount; ++e) {
                const Entity& entity = scene_.entities[range.firstEntity + e];
                if (entity.mesh < scene_.meshes.size() && entity.style != MeshStyle::Water) {
                    const auto [lo, hi] = scene_.meshBounds(entity.mesh);
                    boxes[m].grow(local * (e < range.restTransforms.size() ? range.restTransforms[e].matrix() : glm::mat4(1.0f)), lo, hi);
                }
            }
            if (range.proceduralIndex >= 0) {
                const ProceduralGeometry& pg = *copiesOf[static_cast<std::size_t>(range.proceduralIndex)];
                constexpr std::size_t kMostParts = 20'000;
                if (!pg.instances.empty() && pg.instances.size() <= kMostParts) {
                    const GenerationContext ctx{&scene_.procedurals, &scene_.splines, 0};
                    glm::vec3 c(0.0f);
                    glm::vec3 half(0.0f);
                    detail::sourceBox(pg, ctx, c, half);
                    std::vector<Transform> places;
                    static_cast<void>(pg.generateCloud(ctx, &places));
                    const glm::mat4 own = local * node.procedural.distributionTransform.matrix();
                    for (const Transform& at : places) {
                        boxes[m].grow(own * at.matrix() * pg.sourceTransform.matrix(), c - half, c + half);
                    }
                }
            }
            continue;
        }

        // ---- what stays: models ----
        const Transform world = composed(root, nodeWorldTransform(node));
        const contact::Floating rides = floating(i);
        const auto placedAt = [&](std::size_t e) { // of a range's entities, at rest
            const Entity& entity = scene_.entities[range.firstEntity + e];
            return (e < range.restTransforms.size() ? composed(world, range.restTransforms[e]) : entity.transform).matrix();
        };
        const auto named = [&](const std::string& name) -> const std::string& {
            if (rides.drift != 0) {
                driftByName_[name] = rides.drift;
            }
            return name;
        };
        if (node.kind == NodeKind::Gltf || node.kind == NodeKind::Scene || node.kind == NodeKind::City) {
            Box whole;
            std::string plantMaterial;
            struct Part {
                Box box;
                std::string material;
                std::vector<std::size_t> meshes;
            };
            std::map<std::string, Part, std::less<>> parts; // plants the model names itself
            std::vector<std::size_t> wholeMeshes;
            const auto leans = [&](const Box& box, const std::vector<std::size_t>& meshes) {
                for (const std::size_t e : meshes) {
                    Entity& entity = scene_.entities[e];
                    const glm::vec3 from = placedAt(e - range.firstEntity)[3];
                    const glm::vec3 middle = 0.5f * (box.lo + box.hi);
                    entity.press = {.give = 1.0f, .rootAbove = box.lo.y - from.y, .height = std::max(box.size().y, 1e-3f),
                                    .rootAside = {middle.x - from.x, middle.z - from.z}, .halfWidth = 0.5f * std::max(box.size().x, box.size().z)};
                    entity.unmarked = true;
                }
            };
            for (std::size_t e = 0; e < range.entityCount; ++e) {
                const Entity& entity = scene_.entities[range.firstEntity + e];
                if (entity.mesh >= scene_.meshes.size() || entity.rig != kInvalidRig || entity.corruptEcho != 0 ||
                    scene_.meshes[entity.mesh].indices.empty()) {
                    continue;
                }
                const glm::mat4 m = placedAt(e);
                const auto [lo, hi] = scene_.meshBounds(entity.mesh);
                Box box;
                box.grow(m, lo, hi);
                const std::string_view own = partOfModel(entity.name);
                if (nodeGrowth == Growth::Plant) {
                    whole.grow(glm::mat4(1.0f), box.lo, box.hi);
                    plantMaterial = plantMaterial.empty() ? entity.materialName : plantMaterial;
                    wholeMeshes.push_back(range.firstEntity + e);
                    continue;
                }
                Growth growth = growthFromTags(node) == Growth::Solid ? Growth::Solid : contact::growthFromName(own);
                if (growth == Growth::Unknown && nodeGrowth == Growth::Unknown) {
                    growth = contact::growthFromName(entity.materialName);
                }
                if (growth == Growth::Plant && !isSheet(box)) {
                    // One plant for all the pieces the model gives one name.
                    Part& part = parts[std::string(own)];
                    part.box.grow(glm::mat4(1.0f), box.lo, box.hi);
                    part.material = entity.materialName;
                    part.meshes.push_back(range.firstEntity + e);
                    continue;
                }
                const bool water = entity.style == MeshStyle::Water;
                solids.addPiece(solidMesh(entity.mesh), m,
                                {named(range.entityCount > 1 ? entity.name : node.name),
                                 water ? "water" : surfaceNamed(node, entity.materialName, node.name + " " + std::string(own), "ground"),
                                 -1, water, rides});
            }
            if (whole.valid()) {
                if (isSheet(whole)) {
                    for (std::size_t e = 0; e < range.entityCount; ++e) {
                        const Entity& entity = scene_.entities[range.firstEntity + e];
                        if (entity.mesh < scene_.meshes.size() && entity.rig == kInvalidRig) {
                            solids.addPiece(solidMesh(entity.mesh), placedAt(e),
                                            {named(node.name), surfaceNamed(node, entity.materialName, node.name, "ground"), -1, false, rides});
                        }
                    }
                } else {
                    plants.add(plantIn(whole, plants.addKind({named(node.name), surfaceNamed(node, plantMaterial, node.name, "plant"), scene_.entities[wholeMeshes.front()].sway.motion.givesWay, rides}), -1));
                    leans(whole, wholeMeshes);
                }
            }
            for (const auto& [name, part] : parts) {
                plants.add(plantIn(part.box, plants.addKind({named(node.name + "/" + name), surfaceNamed(node, part.material, name, "plant"), scene_.entities[part.meshes.front()].sway.motion.givesWay, rides}), -1));
                leans(part.box, part.meshes);
            }
            continue;
        }
        if (node.kind == NodeKind::Grid) {
            for (std::size_t e = 0; e < range.entityCount; ++e) {
                const Entity& entity = scene_.entities[range.firstEntity + e];
                if (entity.mesh < scene_.meshes.size()) {
                    solids.addPiece(solidMesh(entity.mesh), placedAt(e), {named(node.name), surfaceNamed(node, {}, "ground", "ground"), -1, false, rides});
                }
            }
            continue;
        }

        // ---- what stays: copies of a model ----
        const auto copies = [&](std::size_t first, std::size_t count, const std::string& what, const std::string& surfaceFrom,
                                bool plant) {
            const ProceduralGeometry& lead = *copiesOf[first];
            constexpr std::size_t kMost = 400'000;
            if (drawn[first] == 0 || lead.instances.empty() || lead.instances.size() > kMost ||
                lead.source.kind == PrimitiveKind::Point || lead.source.kind == PrimitiveKind::Text) {
                return;
            }
            const GenerationContext ctx{&scene_.procedurals, &scene_.splines, 0};
            Box local; // the whole model's: a tree's bark and its leaves are two objects
            for (std::size_t k = first; k < first + count; ++k) {
                glm::vec3 c(0.0f);
                glm::vec3 half(0.0f);
                detail::sourceBox(*copiesOf[k], ctx, c, half);
                local.grow(copiesOf[k]->sourceTransform.matrix(), c - half, c + half);
            }
            const auto placeOf = [](const spatial::InstanceRecord& r) {
                Transform t;
                t.position = glm::vec3(r.position);
                t.rotation = glm::quat(r.rotation.w, r.rotation.x, r.rotation.y, r.rotation.z);
                t.scale = glm::vec3(r.scale);
                return t.matrix();
            };
            if (plant) {
                const std::uint32_t kind = plants.addKind({named(what), surfaceNamed(node, {}, surfaceFrom, "plant"), lead.motion.givesWay, rides});
                for (std::size_t k = 0; k < lead.instances.size(); ++k) {
                    Box box;
                    box.grow(placeOf(lead.instances[k]), local.lo, local.hi);
                    plants.add(plantIn(box, kind, static_cast<std::int32_t>(k)));
                }
                for (std::size_t k = first; k < first + count; ++k) {
                    scene_.procedurals[k].pressGive = 1.0f;
                    scene_.procedurals[k].unmarked = true;
                }
                return;
            }
            for (std::size_t k = first; k < first + count; ++k) {
                const ProceduralGeometry& part = *copiesOf[k];
                if (part.source.kind == PrimitiveKind::Fiber || part.source.kind == PrimitiveKind::Procedural) {
                    continue;
                }
                glm::vec3 c(0.0f);
                glm::vec3 half(0.0f);
                detail::sourceBox(part, ctx, c, half);
                const std::uint32_t mesh = solids.addMesh(
                    [spec = part.source]() -> std::shared_ptr<const MeshData> {
                        if (spec.assetMesh != nullptr) {
                            return spec.assetMesh;
                        }
                        auto made = makeSourceMesh(spec);
                        return made ? std::make_shared<const MeshData>(std::move(*made)) : nullptr;
                    },
                    c - half, c + half, part.meshHash);
                const std::string surface = surfaceNamed(node, {}, surfaceFrom, "ground");
                for (std::size_t n = 0; n < lead.instances.size(); ++n) {
                    solids.addPiece(mesh, placeOf(lead.instances[n]) * part.sourceTransform.matrix(),
                                    {named(what), surface, static_cast<std::int32_t>(n), false, rides});
                }
            }
        };
        if (range.proceduralIndex >= 0 && !node.floats.has_value()) { // what drifts on water is nowhere in particular
            const auto first = static_cast<std::size_t>(range.proceduralIndex);
            const std::string stem = stemOf(node.procedural.source.asset);
            Growth growth = growthOf(node, node.procedural.source.asset);
            if (growth == Growth::Unknown && (node.procedural.motion.active() || node.procedural.source.kind == PrimitiveKind::Fiber)) {
                growth = Growth::Plant; // it sways in the wind
            }
            copies(first, 1 + range.proceduralSubCount, node.name, node.name + " " + stem, growth == Growth::Plant);
        }
        for (const NodeRange::EcologyLayerRun& run : range.ecologyLayers) {
            const world::ScatterLayer& layer = node.ecology.layers[run.layer];
            const spatial::ObstacleType type = entity::classifyScatterLayer(layer);
            const bool plant = type == spatial::ObstacleType::Vegetation || type == spatial::ObstacleType::Trunk;
            copies(run.first, run.count, layer.name, layer.name + " " + stemOf(layer.asset), plant);
        }
    }
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        if (!boxes[i].valid()) {
            continue;
        }
        contact::Body body;
        body.name = sinkOf[i] != nullptr ? sinkOf[i]->entityName() : nodes_[i]->name;
        body.lo = boxes[i].lo;
        body.hi = boxes[i].hi;
        bodies.push_back(std::move(body));
        contactSlots_.push_back({nodes_[i].get(), sinkOf[i], kInvalidRig});
    }
    plants.build();
    solids.build();

    // ---- the things a planned hand meets (ADR-3250) ----
    touchedThings_.clear();
    const auto placeOfCopy = [](const spatial::InstanceRecord& r) {
        Transform t;
        t.position = glm::vec3(r.position);
        t.rotation = glm::quat(r.rotation.w, r.rotation.x, r.rotation.y, r.rotation.z);
        t.scale = glm::vec3(r.scale);
        return t.matrix();
    };
    const auto modelOf = [](const SourceSpec& spec) -> std::shared_ptr<const MeshData> {
        if (spec.kind == PrimitiveKind::Point || spec.kind == PrimitiveKind::Text || spec.kind == PrimitiveKind::Fiber || spec.kind == PrimitiveKind::Procedural) {
            return nullptr;
        }
        if (spec.assetMesh != nullptr) {
            return spec.assetMesh;
        }
        auto made = makeSourceMesh(spec);
        return made ? std::make_shared<const MeshData>(std::move(*made)) : nullptr;
    };
    const auto addCopies = [&](TouchedThing& thing, const CompositionNode& node, int moving, std::size_t first, std::size_t count, const std::string& surfaceFrom, bool plant) {
        const ProceduralGeometry& lead = *copiesOf[first];
        const std::string material = surfaceNamed(node, {}, surfaceFrom, plant ? "plant" : "ground");
        std::vector<glm::mat4> places;
        if (moving < 0) {
            for (const spatial::InstanceRecord& r : lead.instances) {
                places.push_back(placeOfCopy(r));
            }
        } else {
            std::vector<Transform> own;
            static_cast<void>(lead.generateCloud(GenerationContext{&scene_.procedurals, &scene_.splines, 0}, &own));
            for (const Transform& t : own) {
                places.push_back(node.procedural.distributionTransform.matrix() * t.matrix());
            }
        }
        for (std::size_t k = first; k < first + count; ++k) {
            const std::shared_ptr<const MeshData> model = modelOf(copiesOf[k]->source);
            const auto [lo, hi] = model != nullptr ? model->bounds() : std::pair<glm::vec3, glm::vec3>{};
            for (std::size_t n = 0; model != nullptr && n < places.size(); ++n) {
                thing.parts.push_back({moving, kInvalidMesh, model, places[n] * copiesOf[k]->sourceTransform.matrix(), lo, hi, material,
                                       plant ? contact::With::Plant : contact::With::Object, static_cast<std::int32_t>(n)});
            }
        }
    };
    for (const contact::Plan& p : plannedContacts_) {
        if (!p.thing.is || touchedThings_.contains(p.with.node)) {
            continue;
        }
        TouchedThing& thing = touchedThings_[p.with.node];
        for (std::size_t i = 0; i < nodes_.size() && i < ranges_.size(); ++i) {
            const CompositionNode& node = *nodes_[i];
            const NodeRange& range = ranges_[i];
            if (node.name == p.with.node) {
                thing.node = static_cast<int>(i);
            }
            for (const NodeRange::EcologyLayerRun& run : range.ecologyLayers) {
                const world::ScatterLayer& layer = node.ecology.layers[run.layer];
                if (layer.name == p.with.node && thing.node < 0) {
                    thing.node = static_cast<int>(i);
                    const spatial::ObstacleType type = entity::classifyScatterLayer(layer);
                    addCopies(thing, node, -1, run.first, run.count, layer.name + " " + stemOf(layer.asset),
                              type == spatial::ObstacleType::Vegetation || type == spatial::ObstacleType::Trunk);
                }
            }
        }
        for (std::size_t i = 0; thing.node >= 0 && i < nodes_.size() && i < ranges_.size(); ++i) { // it and what hangs from it
            int at = static_cast<int>(i);
            for (std::size_t guard = 0; at >= 0 && at != thing.node && guard <= nodes_.size(); ++guard) {
                at = parentOf[static_cast<std::size_t>(at)];
            }
            const CompositionNode& node = *nodes_[i];
            if (at != thing.node || node.kind == NodeKind::Terrain) {
                continue;
            }
            const NodeRange& range = ranges_[i];
            const Growth nodeGrowth = growthOf(node, node.asset);
            for (std::size_t e = 0; e < range.entityCount; ++e) {
                const Entity& entity = scene_.entities[range.firstEntity + e];
                if (entity.mesh >= scene_.meshes.size() || entity.rig != kInvalidRig || entity.corruptEcho != 0) {
                    continue;
                }
                const std::string_view own = partOfModel(entity.name);
                const bool plant = nodeGrowth == Growth::Plant || (nodeGrowth == Growth::Unknown && contact::growthFromName(own) == Growth::Plant);
                const bool rests = e < range.restTransforms.size();
                const auto [lo, hi] = scene_.meshBounds(entity.mesh);
                thing.parts.push_back({rests ? static_cast<int>(i) : -1, entity.mesh, nullptr, (rests ? range.restTransforms[e] : entity.transform).matrix(), lo, hi,
                                       surfaceNamed(node, entity.materialName, node.name + " " + std::string(own), plant ? "plant" : "ground"),
                                       plant ? contact::With::Plant : contact::With::Object, -1});
            }
            if (range.proceduralIndex >= 0 && node.kind == NodeKind::Procedural) {
                addCopies(thing, node, movingRoot(i) >= 0 || floating(i).drift != 0 ? static_cast<int>(i) : -1, static_cast<std::size_t>(range.proceduralIndex), 1 + range.proceduralSubCount,
                          node.name + " " + stemOf(node.procedural.source.asset), growthOf(node, node.procedural.source.asset) == Growth::Plant);
            }
        }
    }

    // ---- what the terrain is made of ----
    contactTerrain_.clear();
    contactTerrainSurfaces_.clear();
    for (const auto& node : nodes_) {
        if (node->kind == NodeKind::Terrain) {
            contactTerrain_ = node->name;
            for (const world::Biome& biome : node->worldMap.biomes.biomes) {
                contactTerrainSurfaces_.push_back(surfaceNamed(*node, biome.name, node->name, biome.name));
            }
            break;
        }
    }
    contactBodies_.assign(bodies.size(), {});
    resolveCarries(automation, solids, bodies);
    log::debug("contacts: {} bodies, {} plants, {} pieces of solid ground", bodies.size(), plants.size(), solids.size());
    drawnFeet_.clear();
    contactsRespond_ = !plants.empty() || (feet && solids.size() > 0) || !responder_.idle();
    std::vector<contact::Plan> plans = plannedContacts_; // by node; the recorder knows a driven one by its entity
    for (contact::Plan& p : plans) {
        for (contact::PlannedSide* side : {&p.who, &p.with}) {
            if (p.thing.is && side == &p.with) {
                continue;
            }
            for (std::size_t i = 0; i < bodies.size(); ++i) {
                if (contactSlots_[i].node->name == side->node) {
                    side->node = bodies[i].name;
                    break;
                }
            }
        }
    }
    contact::Among among;
    among.ground = contactTerrain_.empty() ? "ground" : contactTerrain_;
    const auto also = [](std::uint64_t& into, std::uint64_t v) { into = (into ^ v) * 0x9e3779b97f4a7c15ull + (into >> 29) + 1; };
    for (const auto& node : nodes_) {
        if (node->kind == NodeKind::Terrain) {
            also(among.groundShape, node->worldMap.structuralHash());
            const glm::mat4 at = composed(root, nodeWorldTransform(*node)).matrix();
            for (int i = 0; i < 16; ++i) {
                also(among.groundShape, std::bit_cast<std::uint32_t>(at[i / 4][i % 4]));
            }
        }
    }
    for (const std::string& surface : contactTerrainSurfaces_) {
        also(among.groundShape, std::hash<std::string>{}(surface));
    }
    const auto alsoMatrix = [&](std::uint64_t& into, const glm::mat4& m) {
        for (int i = 0; i < 16; ++i) {
            also(into, std::bit_cast<std::uint32_t>(m[i / 4][i % 4]));
        }
    };
    for (const auto& [name, thing] : touchedThings_) {
        std::uint64_t& print = among.planned[name];
        also(print, thing.node >= 0 ? 1 : 0);
        const auto place = [&](int node) { // what moves is where its track has it, whatever was edited
            if (node >= 0 && movingRoot(static_cast<std::size_t>(node)) < 0) {
                alsoMatrix(print, composed(root, nodeWorldTransform(*nodes_[static_cast<std::size_t>(node)])).matrix());
            }
        };
        place(thing.node);
        for (const TouchedPart& part : thing.parts) {
            const MeshData* const mesh = part.model != nullptr ? part.model.get() : part.mesh < scene_.meshes.size() ? &scene_.meshes[part.mesh] : nullptr;
            also(print, mesh != nullptr ? mesh->indices.size() : 0);
            alsoMatrix(print, part.local);
            for (const float v : {part.lo.x, part.lo.y, part.lo.z, part.hi.x, part.hi.y, part.hi.z}) {
                also(print, std::bit_cast<std::uint32_t>(v));
            }
            also(print, std::hash<std::string>{}(part.material));
            also(print, static_cast<std::uint64_t>(part.with));
            place(part.node);
        }
        for (const Carry& c : carries_) {
            if (c.thing == name) {
                for (const float v : {c.grip.position.x, c.grip.position.y, c.grip.position.z, c.left.position.x, c.left.position.y, c.left.position.z,
                                      c.left.rotation.x, c.left.rotation.y, c.left.rotation.z}) {
                    also(print, std::bit_cast<std::uint32_t>(v));
                }
                if (c.flight != nullptr) { // it goes on as it began, so a few of its pieces tell it from another
                    const std::vector<contact::Flight::Piece>& pieces = c.flight->pieces();
                    also(print, pieces.size());
                    for (const std::size_t k : {std::size_t{0}, pieces.size() / 2, pieces.size() - 1}) {
                        for (const float v : {pieces[k].middle.x, pieces[k].middle.y, pieces[k].middle.z, pieces[k].spin.x, pieces[k].spin.y, pieces[k].spin.z}) {
                            also(print, std::bit_cast<std::uint32_t>(v));
                        }
                    }
                }
            }
        }
    }
    for (const crowd::AgentInit& a : crowd_.agents()) {
        also(among.others, std::hash<std::string>{}(a.node));
        also(among.others, static_cast<std::uint64_t>(a.group));
    }
    contacts_->configure(std::move(bodies), std::move(plants), std::move(solids), std::move(plans), among);
    measurePutDowns(automation);
}

float Composition::kneeOf(const entity::Entity& body) const {
    for (std::size_t i = 0; contacts_ != nullptr && i < contactSlots_.size(); ++i) {
        if (contactSlots_[i].sink != nullptr && &contactSlots_[i].sink->entity() == &body) {
            const contact::Body& shape = contacts_->bodies()[i];
            return 0.27f * (shape.hi.y - shape.lo.y) * nodeWorldTransform(*contactSlots_[i].node).scale.y;
        }
    }
    return 0.0f;
}

void Composition::standOnModels(const glm::vec3& from, float reach, GroundSample& under) const {
    if (contacts_ == nullptr) {
        return;
    }
    const contact::GroundHit hit = contacts_->solids().below(from, reach);
    if (!hit.found || (under.valid && under.point.y >= hit.point.y) || contacts_->solids().piece(hit.piece).water) {
        return;
    }
    under.valid = true;
    under.point = hit.point;
    under.normal = hit.normal;
}

contact::Ground Composition::contactGround(const glm::vec3& from, float reach) const {
    contact::Ground out;
    float down = reach;
    const auto stand = [&](const glm::vec3& point, const glm::vec3& normal, bool water) {
        down = from.y - point.y;
        out.found = true;
        out.point = point;
        out.normal = normal;
        out.node = contactTerrain_.empty() ? std::string_view("ground") : std::string_view(contactTerrain_);
        out.water = water;
        out.surface = water ? "water" : "ground";
    };
    const auto within = [&](float height) { return height <= from.y && from.y - height <= down; };
    if (groundQuery_ != nullptr || tileGround_.valid()) { // ground that is not the terrain's
        if (const GroundSample at = groundQuery().sampleAt(from); at.valid && within(at.point.y)) {
            stand(at.point, at.normal, at.category == GroundCategory::Water);
        }
    } else if (const world::TerrainQuery query = terrainQuery(); query.valid()) {
        // The height alone first: a full sample is several heights, and most of what asks is above the ground.
        const glm::vec2 p(from.x, from.z);
        if (within(query.map->height(p))) {
            const world::TerrainPoint at = query.at(p);
            if (at.reject != world::TerrainReject::OutOfBounds) {
                stand(glm::vec3(p.x, at.height, p.y), at.normal, at.water);
                if (!at.water && !contactTerrainSurfaces_.empty()) {
                    const world::BiomeWeights w = query.map->biomes.at(at.altitude, at.slope, at.moisture, p);
                    std::size_t best = 0;
                    for (std::size_t b = 1; b < contactTerrainSurfaces_.size(); ++b) {
                        best = w.weights[b] > w.weights[best] ? b : best;
                    }
                    out.surface = contactTerrainSurfaces_[best];
                }
            }
        }
    }
    if (const contact::GroundHit hit = contacts_->solids().below(from, down); hit.found) {
        const contact::SolidMeshes::Piece& piece = contacts_->solids().piece(hit.piece);
        out = contact::Ground{true, hit.point, hit.normal, piece.node, piece.surface, piece.instance, piece.water, piece.floats.drift};
    }
    return out;
}

namespace {

// The point of a triangle nearest to `p`.
glm::vec3 nearestOf(const glm::vec3& p, const glm::vec3& a, const glm::vec3& b, const glm::vec3& c) {
    const glm::vec3 ab = b - a;
    const glm::vec3 ac = c - a;
    const float d1 = glm::dot(ab, p - a);
    const float d2 = glm::dot(ac, p - a);
    if (d1 <= 0.0f && d2 <= 0.0f) {
        return a;
    }
    const float d3 = glm::dot(ab, p - b);
    const float d4 = glm::dot(ac, p - b);
    if (d3 >= 0.0f && d4 <= d3) {
        return b;
    }
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) {
        return a + ab * (d1 / (d1 - d3));
    }
    const float d5 = glm::dot(ab, p - c);
    const float d6 = glm::dot(ac, p - c);
    if (d6 >= 0.0f && d5 <= d6) {
        return c;
    }
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) {
        return a + ac * (d2 / (d2 - d6));
    }
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0.0f && d4 - d3 >= 0.0f && d5 - d6 >= 0.0f) {
        return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
    }
    const float sum = va + vb + vc;
    return sum > 0.0f ? a + ab * (vb / sum) + ac * (vc / sum) : a;
}

} // namespace

contact::Surface Composition::surfaceOf(const contact::Plan& plan, const glm::vec3& from, double now, const world::HistoryAutomation* automation) const {
    contact::Surface out;
    const auto it = touchedThings_.find(plan.with.node);
    if (it == touchedThings_.end() || it->second.node < 0) {
        return out;
    }
    const TouchedThing& thing = it->second;
    const Transform root = rootFold();
    struct At {
        int node = -2;
        bool shown = false;
        glm::mat4 world{1.0f};
    } at;
    const auto go = [&](int node) {
        if (node == at.node) {
            return;
        }
        at = {node, true, glm::mat4(1.0f)};
        if (node >= 0) {
            const CompositionNode& n = *nodes_[static_cast<std::size_t>(node)];
            at.shown = shownForContacts(n, automation, now);
            at.world = composed(root, automation != nullptr ? automatedWorldTransform(n, *automation, now) : nodeWorldTransform(n)).matrix();
        }
    };
    go(thing.node);
    out.there = at.shown;
    if (!out.there) {
        return out;
    }
    const auto names = [&](const TouchedPart& part) {
        out.material = part.material;
        out.with = part.with;
        out.instance = part.instance;
    };
    if (plan.thing.placed) {
        out.found = true;
        out.point = glm::vec3(at.world * glm::vec4(plan.with.point, 1.0f));
        if (plan.thing.normal != glm::vec3(0.0f)) {
            out.normal = glm::normalize(glm::transpose(glm::inverse(glm::mat3(at.world))) * plan.thing.normal);
        }
        if (!thing.parts.empty()) {
            names(thing.parts.front());
        }
        return out;
    }
    float best = std::numeric_limits<float>::max();
    for (const TouchedPart& part : thing.parts) {
        go(part.node);
        if (!at.shown || (plan.thing.instance >= 0 && part.instance != plan.thing.instance)) {
            continue;
        }
        const MeshData* const mesh = part.model != nullptr ? part.model.get() : part.mesh < scene_.meshes.size() ? &scene_.meshes[part.mesh] : nullptr;
        if (mesh == nullptr) {
            continue;
        }
        const glm::mat4 m = at.world * part.local;
        Box box; // first: most copies are nowhere near
        box.grow(m, part.lo, part.hi);
        const float least = glm::length(from - glm::clamp(from, box.lo, box.hi));
        if (least > best) {
            continue;
        }
        const auto place = [&](std::uint32_t v) { return glm::vec3(m * glm::vec4(mesh->vertices[v].position, 1.0f)); };
        for (std::size_t t = 0; t + 2 < mesh->indices.size(); t += 3) {
            const glm::vec3 a = place(mesh->indices[t]);
            const glm::vec3 b = place(mesh->indices[t + 1]);
            const glm::vec3 c = place(mesh->indices[t + 2]);
            const glm::vec3 p = nearestOf(from, a, b, c);
            const float away = glm::length(from - p);
            if (away >= best) {
                continue;
            }
            glm::vec3 normal = glm::cross(b - a, c - a);
            const float area = glm::length(normal);
            if (area < 1e-12f) {
                continue;
            }
            normal /= glm::determinant(glm::mat3(m)) < 0.0f ? -area : area;
            best = away;
            out.found = true;
            out.point = p;
            out.normal = normal;
            names(part);
        }
    }
    return out;
}

void Composition::floatContacts() {
    if (contacts_ == nullptr || contactDrifts_.empty()) {
        return;
    }
    driftsNow_.assign(contactDrifts_.size(), glm::vec3(0.0f));
    for (std::size_t i = 0; i < contactDrifts_.size(); ++i) {
        for (const DriftTerm& t : contactDrifts_[i]) {
            driftsNow_[i] += t.by * cloudBobFor(t.bob);
        }
    }
    contacts_->floatTo(driftsNow_);
}

glm::vec3 Composition::driftAt(std::uint32_t drift, double seconds) const {
    glm::vec3 out(0.0f);
    if (drift > 0 && drift <= contactDrifts_.size()) {
        const world::HistoryAutomation* const automation = historyBank_ != nullptr ? historyBank_->automation() : nullptr;
        for (const DriftTerm& t : contactDrifts_[drift - 1]) {
            out += t.by * cloudBobAt(t.bob, seconds, automation);
        }
    }
    return out;
}

std::uint32_t Composition::driftNamed(std::string_view other) const {
    const auto it = driftByName_.find(other);
    return it == driftByName_.end() ? 0u : it->second;
}

void Composition::recordContacts(double now, const world::HistoryAutomation* automation) {
    if (contacts_ == nullptr) {
        return;
    }
    floatContacts();
    const Transform root = rootFold();
    for (std::size_t i = 0; i < contactSlots_.size(); ++i) {
        const ContactSlot& slot = contactSlots_[i];
        contact::BodyStep& body = contactBodies_[i];
        body.world = composed(root, automation != nullptr ? automatedWorldTransform(*slot.node, *automation, now)
                                                         : nodeWorldTransform(*slot.node))
                         .matrix();
        body.active = shownForContacts(*slot.node, automation, now) &&
                      (slot.sink == nullptr || (slot.sink->entity().active() && !slot.sink->entity().retired()));
        body.playing = {};
        body.feetPlanted = false;
        const Carry* const gone = carryOf(slot.node->name, now); // ADR-3255
        body.flight = gone != nullptr && now > gone->to ? gone->flight.get() : nullptr;
        body.letGo = gone != nullptr ? gone->to : 0.0;
        if (slot.rig == kInvalidRig) {
            continue;
        }
        const SkinnedRig& rig = scene_.rigs[slot.rig];
        if (slot.sink == nullptr) {
            pushAnimation(*slot.node, now, /*warn=*/false); // asks once; a seek has nobody else to ask for it
        }
        if (slot.sink == nullptr || !slot.sink->playing(rig, body.playing)) {
            const int state = rig.player.currentStateIndex();
            if (state < 0) {
                continue; // nothing is playing: it stands in its rest pose, and nothing is known of its feet
            }
            body.playing.clips = &rig.clips.get();
            body.playing.clip = rig.player.states()[static_cast<std::size_t>(state)].clip;
            body.playing.time = rig.player.stateTime(rig.clips, now);
            body.playing.rate = rig.player.currentSpeed();
            body.playing.played = rig.player.stateTime(now);
            body.playing.settled = !rig.player.blending(now);
            const AnimationPlayer::Clock clock = rig.player.clock();
            body.playing.settledAt = clock.blendStart + static_cast<double>(clock.blendDuration);
            if (body.playing.clip < rig.clipContacts.size() && !rig.clipContacts[body.playing.clip].empty()) {
                body.playing.contacts = &rig.clipContacts[body.playing.clip];
            }
        }
        if (slot.sink != nullptr && slot.sink->entity().locomotion().hasGroundPlane) {
            for (const PoseLayer& layer : rig.layers.layers()) {
                body.feetPlanted = body.feetPlanted ||
                                   (layer.kind == PoseLayerKind::Foot && layer.drive == PoseLayerDrive::Ground &&
                                    layer.weight * rig.layers.fit().forLayer(layer) > 0.0f); // none of it, where a cue plays its clip as it is
            }
        }
    }
    const contact::GroundFn ground = [this](const glm::vec3& from, float reach) { return contactGround(from, reach); };
    contacts_->step(now, contactBodies_, ground, [&](const contact::Plan& plan, const glm::vec3& from) {
        if (plan.carry.is) { // ADR-3254: a thing that goes with the hand has gone some way by the end of this step
            for (const Reached& r : carryReached_) {
                if (r.who == plan.who.node && r.joint == plan.who.joint && r.from == plan.from && r.with == plan.with) {
                    return r.surface;
                }
            }
        }
        return surfaceOf(plan, from, now, automation);
    });
    if (!contactMeasuring_) {
        return;
    }
    std::vector<glm::mat4> model;
    std::vector<glm::vec3> joints;
    std::vector<std::uint8_t> straight;
    for (std::size_t i = 0; i < contactSlots_.size(); ++i) {
        const ContactSlot& slot = contactSlots_[i];
        if (!contactBodies_[i].active || !contactBodies_[i].feetPlanted || !scene_.rigs[slot.rig].posedByReplay) {
            continue;
        }
        const SkinnedRig& rig = scene_.rigs[slot.rig];
        poseToModel(rig.skeleton, rig.pose, model);
        joints.clear();
        straight.clear();
        for (const std::string& foot : contacts_->bodies()[i].feet) {
            const int joint = rig.skeleton.find(foot);
            joints.emplace_back(contactBodies_[i].world * (joint >= 0 ? model[static_cast<std::size_t>(joint)][3] : glm::vec4(0, 0, 0, 1)));
            std::uint8_t reached = 0;
            const std::vector<PoseLayer>& layers = rig.layers.layers();
            for (std::size_t l = 0; l < layers.size() && l < rig.layers.ikStatuses().size(); ++l) {
                if (layers[l].kind == PoseLayerKind::Foot && layers[l].chainTip == foot && rig.layers.ikStatuses()[l] == IkStatus::Clamped) {
                    reached = 1;
                }
            }
            straight.push_back(reached);
        }
        contacts_->measure(i, contactBodies_[i], joints, straight, drawnFeet_);
    }
}

// ADR-3235. From the log and this instant alone, so a frame has the same presses however it was reached.
void Composition::pressPlants(const FrameTime& time) {
    Scene::Presses& out = scene_.presses;
    if (contacts_ == nullptr || !contactResponses_ || !contactsRespond_) {
        marksNow_.clear();
        out.now.clear();
        out.before.clear();
        return;
    }
    if (time.renderTime != pressedAt_) { // a frame can be worked out twice: a look or a leg changed in it
        std::swap(out.now, out.before);
        pressedAt_ = time.renderTime;
    }
    contacts_->present(present_);
    contact::pressesAt(contacts_->log(), present_, time.renderTime, out.now);
    growMarks(time.renderTime);
    for (const contact::MarkNow& n : marksNow_) { // ADR-3246: grass that stays down
        const contact::Mark& m = *n.mark;
        const float far = glm::length(glm::vec2(m.point.x - scene_.camera.position.x, m.point.z - scene_.camera.position.z));
        const float lies = n.flatten * (1.0f - glm::smoothstep(60.0f, 80.0f, far));
        if (lies > 0.0f) {
            contact::Press p;
            const glm::vec3 drift = driftAt(m.drift, time.renderTime);
            p.at = glm::vec2(m.point.x + drift.x, m.point.z + drift.z);
            p.along = 0.8f * glm::vec2(m.direction.x, m.direction.z);
            p.radius = std::max(0.75f * std::max(m.length, m.width), 0.5f);
            p.amount = lies;
            out.now.push_back(p);
        }
    }

    if (const wind::CameraWakeParams& wake = scene_.environment.wind.wake; wake.enabled) {
        const Camera& camera = scene_.camera;
        const contact::Ground ground = contactGround(camera.position, 2.0f * wake.radius);
        const float above = ground.found ? camera.position.y - ground.point.y : 1.0e6f;
        contact::Press p;
        p.at = glm::vec2(camera.position.x, camera.position.z);
        const glm::vec2 ahead = glm::vec2(camera.target.x, camera.target.z) - p.at;
        p.along = glm::length(ahead) > 1e-4f ? 0.5f * glm::normalize(ahead) : glm::vec2(0.0f);
        p.radius = std::max(wake.radius, 0.1f);
        p.amount = 1.0f - glm::smoothstep(0.8f * p.radius, 1.6f * p.radius, above);
        if (p.amount > 0.0f) {
            out.now.push_back(p);
        }
    }

    const auto nearPlants = [&](const glm::vec2& lo, const glm::vec2& hi) {
        bool any = false;
        contacts_->plants().near(lo, hi, [&](std::uint32_t) { any = true; });
        return any;
    };
    std::erase_if(out.now, [&](const contact::Press& p) { return !nearPlants(p.at - p.radius, p.at + p.radius); });

    // A crowd's people are not in the log: where each is going says where it was.
    const crowd::CrowdState& state = crowd_.state();
    for (std::size_t i = 0; i < crowd_.size(); ++i) {
        contact::Present body;
        body.base = crowd_.pose(i, time.renderTime).position;
        body.radius = crowdDesc_.groups[static_cast<std::size_t>(crowd_.agents()[i].group)].radius;
        const float speed = glm::length(state.vel[i]);
        const glm::vec2 way = speed > 0.05f ? state.vel[i] / speed : glm::vec2(0.0f);
        body.direction = glm::vec3(way.x, 0.0f, way.y);
        body.along = glm::smoothstep(0.05f, 0.4f, speed);
        const glm::vec2 at(body.base.x, body.base.z);
        const float trail = std::min(speed * 3.9f, 5.0f); // until they are upright
        const glm::vec2 far = at - way * trail;
        const glm::vec2 pad(2.0f * body.radius + 0.5f);
        if (nearPlants(glm::min(at, far) - pad, glm::max(at, far) + pad)) {
            contact::trailOf(body, speed, trail, out.now);
        }
    }
    if (time.deltaTime <= 0.0) {
        out.before = out.now;
    }
}

// ---- ADR-3238: the rules ----

namespace {
// They are in the order of the crowd's steps, and out of it only within one.
std::size_t firstFrom(const crowd::Footfalls& feet, double at) {
    std::size_t lo = 0, hi = feet.size();
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        if (feet[mid].at < at) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}
} // namespace

void Composition::setContactRules(contact::RuleSet rules) {
    contactRules_ = std::move(rules);
    contactRulesText_ = contactRules_.empty() ? std::string() : contact::rulesToJson(contactRules_).dump();
    responder_.set(contactRules_, contactShots_);
    contactsStale_ = true; // it may name the surfaces otherwise, or be the first thing here that answers anything
    sentFrom_ = 0;
    marksFrom_ = 0;
    pulseless_.clear();
}

void Composition::setContactShots(std::vector<contact::ShotSpan> shots) {
    if (shots == contactShots_) {
        return;
    }
    contactShots_ = std::move(shots);
    contactShotsKey_ = 0;
    for (const contact::ShotSpan& s : contactShots_) {
        for (const std::uint64_t v : {std::uint64_t{std::hash<std::string>{}(s.name)}, std::bit_cast<std::uint64_t>(s.from), std::bit_cast<std::uint64_t>(s.to)}) {
            contactShotsKey_ ^= v + 0x9e3779b97f4a7c15ull + (contactShotsKey_ << 6) + (contactShotsKey_ >> 2);
        }
    }
    responder_.set(contactRules_, contactShots_);
    sentFrom_ = 0;
    marksFrom_ = 0;
}

std::string Composition::surfaceNamed(const CompositionNode& node, std::string_view material, std::string_view name,
                                      std::string_view fallback) const {
    if (const std::string_view own = contact::namedSurface(contactRules_, material, name, node.tags); !own.empty()) {
        return std::string(own);
    }
    return node.kind == NodeKind::Terrain ? contact::surfaceName({}, fallback, "ground") : contact::surfaceName(material, name, fallback);
}

void Composition::syncCrowdFeet() {
    const bool wanted = contacts_ != nullptr && !crowd_.empty() &&
                        std::any_of(contactRules_.rules.begin(), contactRules_.rules.end(), [&](const contact::Rule& r) {
                            const auto& kinds = r.when.kinds;
                            return (kinds.empty() || std::find(kinds.begin(), kinds.end(), contact::Kind::Foot) != kinds.end()) &&
                                   std::any_of(crowdDesc_.groups.begin(), crowdDesc_.groups.end(),
                                               [&](const crowd::GroupDesc& g) { return contact::anyOf(r.when.entity, g.name); });
                        });
    if (!wanted) {
        crowd_.setFeet({}, 0);
        return;
    }
    const std::uint64_t key = contactKey_ | 1u;
    if (key == crowd_.feetKey()) {
        return;
    }
    const auto feet = std::make_shared<contact::CrowdFeet>(crowdMembers());
    crowd_.setFeet(
        [this, feet](const crowd::CrowdWorld& world, crowd::Footfalls& out) {
            if (!contactDrifts_.empty()) { // ADR-3260: the crowd's own second, which is not the one drawn
                const auto was = replayed_;
                replayed_ = Replayed{static_cast<double>(world.step()) / crowd::kStepsPerSecond, historyBank_ != nullptr ? historyBank_->automation() : nullptr};
                floatContacts();
                replayed_ = was;
            }
            feet->step(world, [&](const contact::CrowdFeet::Down& down) {
                crowd::Footfall f;
                f.at = down.at;
                f.point = down.point;
                f.yaw = down.yaw;
                f.toes = down.toes;
                f.sole = down.sole;
                f.print = down.print;
                const float blend = crowdDesc_.groups[static_cast<std::size_t>(crowd_.agents()[down.person].group)].gait.blend;
                f.prints = down.at - down.since >= static_cast<double>(blend); // else half of another clip is still in the picture
                const float height = feet->bodyOf(down.person).height;
                f.intensity = contact::impactIntensity(down.speed, height);
                f.size = height;
                f.agent = static_cast<std::uint32_t>(down.person);
                const float knee = 0.27f * height;
                std::string_view surface = "ground";
                if (const contact::Ground ground = contactGround(down.point + glm::vec3(0.0f, knee, 0.0f), 2.0f * knee); ground.found) {
                    f.point = ground.point;
                    f.water = ground.water;
                    surface = ground.surface;
                }
                f.print.y = f.point.y;
                if (const contact::Ground ground = contactGround(f.print + glm::vec3(0.0f, knee, 0.0f), 2.0f * knee);
                    ground.found && !ground.water && std::abs(ground.point.y - f.point.y) < 0.15f * height) {
                    f.print.y = ground.point.y;
                }
                auto it = std::find(crowdSurfaces_.begin(), crowdSurfaces_.end(), surface);
                if (it == crowdSurfaces_.end()) {
                    it = crowdSurfaces_.insert(it, std::string(surface));
                }
                f.surface = static_cast<std::uint16_t>(it - crowdSurfaces_.begin());
                out.push(f);
            });
        },
        key);
}

void Composition::contactCauses(double from, double to, std::vector<contact::Cause>& out) const {
    out.clear();
    if (contacts_ == nullptr) {
        return;
    }
    // Both lists are in the order of the steps, and what a step notes began within it.
    constexpr double kStep = 1.0;
    const contact::ContactLog& log = contacts_->log();
    for (std::size_t i = log.records().size(); i-- > 0;) {
        const contact::Record& r = log.records()[i];
        if (r.begin < from - kStep) {
            break;
        }
        if (r.begin >= from && r.begin <= to && r.state == contact::State::Touched) {
            out.push_back(contact::causeOf(log, static_cast<std::uint32_t>(i), contactRules_));
        }
    }
    const crowd::Footfalls& feet = crowd_.state().feet;
    for (std::size_t i = firstFrom(feet, from - kStep); i < feet.size() && feet[i].at <= to + kStep; ++i) {
        const crowd::Footfall& f = feet[i];
        if (f.at >= from && f.at <= to) {
            out.push_back(contact::causeOf(f, crowdDesc_.groups[static_cast<std::size_t>(crowd_.agents()[f.agent].group)].name,
                                           crowdSurfaces_[f.surface]));
        }
    }
}

// What is marked at `now`. The log up to then: only what has been added since the last frame, or all of it after a seek.
void Composition::growMarks(double now) {
    marksNow_.clear();
    if (!responder_.wants(contact::Do::Mark)) {
        return;
    }
    const std::uint64_t from = contacts_->generation() + 1;
    if (from != marksFrom_ || now < marksTo_) {
        marks_.clear();
        markRecords_ = markPrints_ = markSamples_ = 0;
        marksTo_ = -1.0;
        marksFrom_ = from;
    }
    const contact::ContactLog& log = contacts_->log();
    const auto add = [&](contact::Cause cause, std::string_view on) { // on what floats, where that rests
        cause.drift = driftNamed(on);
        cause.point -= driftAt(cause.drift, cause.at);
        marks_.add(cause, responder_);
    };
    for (; markRecords_ < log.records().size(); ++markRecords_) {
        const contact::Record& r = log.records()[markRecords_];
        if (r.state == contact::State::Touched && r.kind != contact::Kind::Foot) {
            const contact::Cause cause = contact::causeOf(log, static_cast<std::uint32_t>(markRecords_), contactRules_);
            add(cause, cause.other);
        }
    }
    for (; markPrints_ < log.prints().size(); ++markPrints_) {
        const contact::Cause print = contact::causeOf(log, log.prints()[markPrints_], contactRules_);
        add(print, print.other);
    }
    contact::Cause cause;
    for (; markSamples_ < log.path().size(); ++markSamples_) {
        if (contact::causeOf(log, static_cast<std::uint32_t>(markSamples_), contactRules_, cause)) {
            const contact::NameId on = log.path()[markSamples_].on;
            add(cause, on == contact::kNoName ? std::string_view{} : std::string_view(log.name(on)));
        }
    }
    const crowd::Footfalls& feet = crowd_.state().feet;
    for (std::size_t i = firstFrom(feet, marksTo_ - 1.0); i < feet.size() && feet[i].at <= now + 1.0; ++i) {
        if (const crowd::Footfall& f = feet[i]; f.prints && f.at > marksTo_ && f.at <= now) {
            contact::Cause c = contact::causeOf(f, crowdDesc_.groups[static_cast<std::size_t>(crowd_.agents()[f.agent].group)].name, crowdSurfaces_[f.surface]);
            c.point = f.print;
            c.direction = glm::vec3(std::sin(f.toes), 0.0f, std::cos(f.toes));
            c.sole = f.sole;
            marks_.add(c, responder_);
        }
    }
    marksTo_ = std::max(marksTo_, now);
    marks_.at(now, contactRules_, marksNow_);
}

void Composition::answerContacts(const FrameTime& time) {
    ContactAnswers& out = scene_.answers;
    out.glows.clear();
    out.bursts.clear();
    out.ripples.clear();
    out.marks.clear();
    answers_.clear();
    if (contacts_ == nullptr || !contactResponses_ || responder_.idle()) {
        return;
    }
    const double now = time.renderTime;
    if (!marksNow_.empty()) {
        out.marks.reserve(marksNow_.size());
        for (const contact::MarkNow& n : marksNow_) {
            const contact::Mark& m = *n.mark;
            const glm::vec2 way(m.direction.x, m.direction.z);
            const float far = glm::length(way);
            const glm::vec3 at = m.point + driftAt(m.drift, now);
            out.marks.push_back({at, m.normal, far > 1e-4f ? way / far : glm::vec2(0.0f, 1.0f), m.length, m.width, n.depth, n.rim, n.wet, n.stain,
                                 n.glow, m.color, static_cast<std::uint32_t>(m.shape), m.storey, n.trodden, m.tread});
            if (n.glow > 0.0f) {
                out.glows.push_back({at, 0.62f * std::max(m.length, m.width) + 0.05f, m.color * n.glow});
            }
        }
    }
    contactCauses(now - responder_.longest(), now, causes_);
    responder_.at(causes_, now, answers_);
    for (contact::Answer& a : answers_) {
        if (const std::uint32_t drift = driftNamed(a.cause.other); drift != 0) { // it goes with what it is on
            a.cause.point += driftAt(drift, now) - driftAt(drift, a.cause.at);
        }
        const contact::Response& r = a.what;
        const contact::Cause& c = a.cause;
        const double age = now - c.at;
        const float hard = (0.5f + 0.5f * c.intensity) * a.weight;
        switch (r.kind) {
        case contact::Do::Glow: {
            const auto old = static_cast<float>(age / r.seconds());
            out.glows.push_back({c.point, r.number("radius") + r.number("grow") * old * (2.0f - old),
                                 r.color("color") * (r.number("intensity") * hard * contact::envelope(age, r.seconds()))});
            break;
        }
        case contact::Do::Burst: {
            ContactBurst b;
            b.at = c.point;
            b.normal = c.normal;
            b.along = c.direction;
            if (c.with == contact::With::Plant) { // it shakes loose and goes up, not out of the side that was touched
                b.normal = glm::normalize(glm::vec3(0.35f * c.normal.x, 1.0f, 0.35f * c.normal.z));
                b.wide = 0.18f;
                b.lies = false;
            }
            b.color = r.color("color");
            b.glow = r.number("glow");
            b.count = std::max(1.0f, std::round(r.number("count") * hard));
            b.size = r.number("size");
            b.speed = r.number("speed") * (0.6f + 0.4f * c.intensity);
            b.life = r.number("life");
            b.spread = r.number("spread");
            b.fall = r.number("fall");
            b.age = static_cast<float>(age);
            const auto bits = std::bit_cast<std::uint64_t>(c.at);
            b.seed = static_cast<std::uint32_t>((bits ^ (bits >> 29)) * 0x9e3779b1u) ^ (c.index * 0x85ebca6bu) ^ (a.rule * 31u + a.response);
            out.bursts.push_back(b);
            break;
        }
        case contact::Do::Ripple:
            out.ripples.push_back({c.point, r.number("radius"), r.number("strength") * hard, r.number("life"), static_cast<float>(age)});
            break;
        case contact::Do::Signal:
        case contact::Do::Pulse:
        case contact::Do::Sound:
        case contact::Do::Mark: break;
        }
    }
}

void Composition::applyContactPulses(params::ParameterSet& params, double now, double step) {
    if (contacts_ == nullptr || !contactResponses_ || !responder_.wants(contact::Do::Pulse)) {
        return;
    }
    contactCauses(now - responder_.longest(), now - step + 1e-6, causes_);
    responder_.at(causes_, now, pulses_);
    std::reverse(pulses_.begin(), pulses_.end()); // sums of floats, always in one order
    for (const contact::Answer& a : pulses_) {
        if (a.what.kind != contact::Do::Pulse) {
            continue;
        }
        const std::string path = contact::pulsePath(a.what.text, a.cause);
        params::IParameter* parameter = params.find(prefix_ + path);
        if (parameter == nullptr) {
            parameter = params.find(path);
        }
        if (parameter == nullptr) {
            if (pulseless_.insert(path).second) {
                log::warn("contacts: rule '{}' pulses '{}', and there is no such parameter", contactRules_.rules[a.rule].name, path);
            }
            continue;
        }
        const float add = a.what.number("amount") * (0.5f + 0.5f * a.cause.intensity) * contact::envelope(now - a.cause.at, a.what.seconds());
        for (std::size_t i = 0; i < parameter->componentCount(); ++i) {
            parameter->setFinalComponent(i, parameter->finalComponent(i) + add);
        }
    }
}

std::vector<std::string> Composition::contactSignalNames() const {
    std::vector<std::string> out;
    for (const contact::Rule& rule : contactRules_.rules) {
        for (const contact::Response& r : rule.does) {
            if (r.kind == contact::Do::Signal && std::find(out.begin(), out.end(), r.text) == out.end()) {
                out.push_back(r.text);
            }
        }
    }
    for (const contact::Override& o : contactRules_.overrides) {
        for (const auto& [path, value] : o.set) {
            if (path == "signal.name" && std::find(out.begin(), out.end(), value.get<std::string>()) == out.end()) {
                out.push_back(value.get<std::string>());
            }
        }
    }
    return out;
}

const std::map<std::string, std::vector<Composition::ContactSignal>>& Composition::contactSignals(double now, double step) {
    const std::uint64_t from = contacts_ != nullptr ? contacts_->generation() + 1 : 0;
    const double to = now - step + 1e-6;
    if (from != sentFrom_ || to < sentTo_) {
        sent_.clear();
        sentRecords_ = 0;
        sentTo_ = -1.0;
        sentFrom_ = from;
        ++sentRevision_;
    }
    if (contacts_ == nullptr || !contactResponses_ || !responder_.wants(contact::Do::Signal)) {
        return sent_;
    }
    causes_.clear();
    const contact::ContactLog& log = contacts_->log();
    for (; sentRecords_ < log.records().size() && log.records()[sentRecords_].begin <= to; ++sentRecords_) {
        if (log.records()[sentRecords_].state == contact::State::Touched) {
            causes_.push_back(contact::causeOf(log, static_cast<std::uint32_t>(sentRecords_), contactRules_));
        }
    }
    const crowd::Footfalls& feet = crowd_.state().feet;
    for (std::size_t i = firstFrom(feet, sentTo_ - 1.0); i < feet.size() && feet[i].at <= to + 1.0; ++i) {
        if (const crowd::Footfall& f = feet[i]; f.at > sentTo_ && f.at <= to) {
            causes_.push_back(contact::causeOf(f, crowdDesc_.groups[static_cast<std::size_t>(crowd_.agents()[f.agent].group)].name,
                                               crowdSurfaces_[f.surface]));
        }
    }
    sentTo_ = std::max(sentTo_, to);
    responder_.all(causes_, pulses_);
    for (const contact::Answer& a : pulses_) {
        if (a.what.kind == contact::Do::Signal && a.held == contact::Held::No) {
            std::vector<ContactSignal>& list = sent_[a.what.text];
            const auto at = std::upper_bound(list.begin(), list.end(), a.cause.at, [](double t, const ContactSignal& s) { return t < s.at; });
            list.insert(at, {a.cause.at, a.cause.intensity});
            ++sentRevision_;
        }
    }
    return sent_;
}

} // namespace avgen::scene
