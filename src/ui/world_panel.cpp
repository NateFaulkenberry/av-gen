#include "ui/world_panel.hpp"

#include "ui/param_widget.hpp"

#include "ui/style.hpp"
#include "params/preset.hpp"
#include "scene/composition.hpp"
#include "scene/temporal_settings.hpp"
#include "stage/staging.hpp"
#include "ui/world_editor.hpp"
#include "ui/edit/param_tree.hpp"
#include "ui/kit/controls.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/menu.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/property_row_logic.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/theme.hpp"

#include <fmt/format.h>
#include <imgui.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <span>
#include <unordered_map>

namespace avgen::ui {

namespace {

// A name as it reads in a list: its first letter is a capital.
std::string named(std::string_view word) {
    std::string out(word);
    if (!out.empty() && out[0] >= 'a' && out[0] <= 'z') {
        out[0] = static_cast<char>(out[0] - 'a' + 'A');
    }
    return out;
}

[[nodiscard]] bool has(std::string_view text, std::string_view part) {
    const auto same = [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); };
    return part.empty() || std::search(text.begin(), text.end(), part.begin(), part.end(), same) != text.end();
}

// A label and one of a few names.
bool pickRow(const char* label, int* value, std::span<const char* const> names, const char* tip = nullptr) {
    (void)kit::fieldRow(label);
    const bool changed = kit::combo((std::string("##") + label).c_str(), value, names.data(), static_cast<int>(names.size()));
    kit::rowTip(tip);
    return changed;
}

// What a knob moves, one line each.
void targetRows(const std::vector<app::WorldMacroTarget>& targets) {
    for (std::size_t i = 0; i < targets.size(); ++i) {
        const app::WorldMacroTarget& t = targets[i];
        kit::listRow(("target" + std::to_string(i)).c_str(),
                     {.name = t.path, .detail = fmt::format("{:.2f} to {:.2f}", t.min, t.max), .first = i == 0, .tooltip = t.path.c_str()});
    }
}

std::string secondsText(double seconds) { return fmt::format("{:.2f} s", seconds); }

// ---- ADR-410: Frame echo --------------------------------------------------------------------------
//
// A scene-level post setting (`temporal/<effect>/...`), NOT an effect instance: ADR-702 made effects
// things attached to owners, and a temporal pass over the finished image belongs to no owner. It
// lived in the removed World Effects panel as its "Reality / Temporal / Digital" section; it is
// drawn here, on the Environment selection, with the same rows and the same history disclosure.
void drawFrameEcho(app::Engine& engine) {
    const std::string prefix = scene::temporalParameterPrefix(scene::TemporalEffectKind::FrameEcho);
    params::IParameter* on = engine.params().find(prefix + "enabled");
    const bool isOn = on != nullptr && on->baseComponent(0) >= 0.5f;
    if (!kit::beginCard({.id = "Frame echo", .title = "Frame echo", .state = {.text = isOn ? "On" : "Off", .dot = isOn ? 1 : 0}, .startsOpen = isOn})) {
        kit::endCard();
        return;
    }
    if (on != nullptr) {
        bool v = isOn;
        // The limit an author needs at the moment of choosing (ADR-410): an echo over fog moving with the surface
        // behind it looks exactly like a bug.
        if (kit::checkRow("On", &v,
                          "A moving object leaves a trail of where it was. Solid things only: over fog, aurora and the vortex it follows what is behind them.")) {
            engine.setAuthoredBaseWithoutUndo(*on, 0, v ? 1.0f : 0.0f);
        }
    }

    // ADR-410, phrased as what to do: "3 of 8 frames" says the picture is on its way.
    const scene::TemporalHistoryReport& report = engine.temporalHistoryReport();
    if (report.stalled) {
        kit::cardNote(kit::Tone::Warning, "The echo has no frames to use, so the render will look different.");
    } else if (report.settling()) {
        kit::textRow("Filling", fmt::format("{} of {} frames", report.framesValid, report.framesNeeded));
    } else if (report.framesNeeded > 0) {
        kit::textRow("Keeps", fmt::format("{} frames, {:.1f} MB", report.framesValid, static_cast<double>(report.bytes) / (1024.0 * 1024.0)));
    }

    for (const EffectRow& r : temporalEchoRows()) {
        if (!r.section.empty()) {
            ImGui::Dummy(ImVec2(0.0f, 2.0f));
            kit::strong(r.section);
        }
        const std::string path = prefix + std::string(r.leaf);
        params::IParameter* p = engine.params().find(path);
        if (p == nullptr) {
            continue;
        }
        const std::string label(r.label);
        const std::string tip(r.tip);
        const std::string format = r.format.empty() ? std::string("%.2f") : std::string(r.format);
        ImGui::PushID(path.c_str());
        if (r.color) {
            float rgb[4] = {p->baseComponent(0), p->baseComponent(1), p->baseComponent(2), 1.0f};
            (void)kit::fieldRow(label);
            const bool changed = kit::colour("##c", rgb, false, p->hardMax(0));
            kit::rowTip(tip.empty() ? nullptr : tip.c_str());
            if (changed) {
                for (std::size_t i = 0; i < 3; ++i) {
                    engine.setAuthoredBaseWithoutUndo(*p, i, rgb[i]);
                }
            }
        } else {
            float v = p->baseComponent(0);
            if (kit::sliderRow(label.c_str(), &v, p->softMin(0), p->softMax(0), format.c_str(), tip.empty() ? nullptr : tip.c_str(),
                               r.logarithmic ? ImGuiSliderFlags_Logarithmic : 0, {p->hardMin(0), p->hardMax(0)})) {
                engine.setAuthoredBaseWithoutUndo(*p, 0, v);
            }
        }
        ImGui::PopID();
    }
    kit::endCard();
}

} // namespace

WorldSelection WorldPanel::selection() const {
    store_->syncSelection(); // a write the world editor made this frame is seen this frame
    return worldSelectionOf(store_->workspace.project);
}

AuthoringLayer WorldPanel::layer() const { return store_->authoringLayer; }

void WorldPanel::setLayer(AuthoringLayer choice) { store_->authoringLayer = choice; }

void WorldPanel::select(const WorldSelection& choice) {
    selectWorld(*store_, choice);
}

namespace {

// Everything that writes to exactly this path. `influencesOf` below is this plus what the node
// inherits from above it.
std::vector<Influence> directInfluencesOf(app::Engine& engine, const std::string& path) {
    std::vector<Influence> out;
    for (const params::ModRoute& r : engine.modulator().routes()) {
        if (r.target != path || !r.enabled) {
            continue;
        }
        Influence i;
        i.kind = Influence::Kind::Route;
        i.source = r.source;
        // "response.onset  -  onset (any attack, level-free)": the name the route stores and what it is, as
        // the Modulation panel's picker lists it, so "why is this moving?" answers in words.
        if (const auto id = engine.signals().find(r.source)) {
            i.source = routeSourceItem(engine.signals().info(*id));
        }
        i.detail = "amount " + std::to_string(r.amount);
        i.value = r.lastOutput;
        i.routeSource = r.source;
        i.routeTarget = r.target;
        out.push_back(std::move(i));
    }
    for (const params::Track& t : engine.timeline().tracks()) {
        if (t.target != path || !t.enabled) {
            continue;
        }
        Influence i;
        i.kind = Influence::Kind::Timeline;
        i.source = "timeline";
        i.detail = std::to_string(t.keys.size()) + " keys";
        out.push_back(std::move(i));
    }
    // ADR-1043: the project palette writes its bound targets after the routes.
    for (const params::PaletteBinding& b : engine.palette().bindings) {
        if (b.target != path || engine.palette().empty()) {
            continue;
        }
        Influence i;
        i.kind = Influence::Kind::Palette;
        i.source = "palette role '" + b.role + "'";
        i.detail = b.mode == params::PaletteMode::Multiply ? "multiply" : "replace";
        out.push_back(std::move(i));
    }
    for (const params::Cue& c : engine.timeline().cues()) {
        const params::Preset* preset = c.preset.empty() ? nullptr : engine.presets().find(c.preset);
        if (preset != nullptr && preset->values.count(path) != 0) {
            Influence i;
            i.kind = Influence::Kind::Cue;
            i.source = c.name.empty() ? c.preset : c.name;
            i.detail = "preset '" + c.preset + "' at " + std::to_string(c.time);
            out.push_back(std::move(i));
        }
    }
    for (const app::SceneState& s : engine.states().states) {
        const params::Preset* preset = s.preset.empty() ? nullptr : engine.presets().find(s.preset);
        if (preset != nullptr && preset->values.count(path) != 0) {
            Influence i;
            i.kind = Influence::Kind::State;
            i.source = s.name;
            i.detail = "preset '" + s.preset + "'";
            out.push_back(std::move(i));
        }
    }
    // The behaviour layer (ADR-088, ADR-211). Entities write a `MotionOffset` straight onto their
    // node's transform parameters -- `entity.cpp` calls `setFinalComponent` on position, rotation
    // and scale -- so a body with a hover, a sway or a walk cycle is moving for a reason this panel
    // has to be able to name. It could not, and said "nothing modulates this object; its parameters
    // are static" about a character walking across the valley.
    //
    // Matched on the parameter path rather than by asking the entity what it drives: an entity's
    // node is `desc.node` (or its name), and the three parameters it writes are that node's
    // transform. Deriving the paths here keeps the check in one place and means a behaviour that
    // writes nothing this frame is still listed -- the question is "what can move this", not "what
    // moved it in the last sixteen milliseconds".
    // ADR-2223 (115): a navigated crowd writes its members' position and rotation finals
    // (`Composition::driveNavigatedCrowd`), so a member is moved by its group.
    if (const scene::Composition* comp = const_cast<app::Engine&>(engine).composition()) {
        const crowd::CrowdWorld& navigated = comp->navigatedCrowd();
        for (const crowd::AgentInit& a : navigated.agents()) {
            const std::string base = "nodes/" + a.node + "/";
            if (path == base + "position" || path == base + "rotation") {
                Influence i;
                i.kind = Influence::Kind::Crowd;
                i.source = navigated.desc().groups[static_cast<std::size_t>(a.group)].name;
                i.detail = "navigated crowd";
                out.push_back(std::move(i));
            }
        }
    }
    if (const scene::Composition* comp = const_cast<app::Engine&>(engine).composition()) {
        for (const auto& entity : comp->entityWorld().entities()) {
            if (entity == nullptr) {
                continue;
            }
            const entity::EntityDesc& desc = entity->desc();
            const std::string node = desc.node.empty() ? desc.name : desc.node;
            const std::string base = "nodes/" + node + "/";
            if (path != base + "position" && path != base + "rotation" && path != base + "scale") {
                continue;
            }
            for (const entity::BehaviorDesc& b : desc.behaviors) {
                Influence i;
                i.kind = Influence::Kind::Entity;
                i.source = desc.name;
                i.detail = b.name.empty() ? b.kind : b.kind + " '" + b.name + "'";
                out.push_back(std::move(i));
            }
            if (desc.behaviors.empty()) {
                // An entity with no behaviours still moves if the action system is driving it
                // (ADR-096 writes the transform directly), so its presence is the answer.
                Influence i;
                i.kind = Influence::Kind::Entity;
                i.source = desc.name;
                i.detail = "entity";
                out.push_back(std::move(i));
            }
        }
    }
    // The staging layer (ADR-210, ADR-241). A scenario writes a parameter's *base* directly --
    // `Staging::writeParameter` -- so a tractor beam's visibility, a particle system's spawn rate or
    // any absolute path a `set` step names is driven by something no other branch here can see. The
    // entity branch above names a staged *body*, because a scenario moves one through
    // `DirectorMotion`; it says nothing about the parameters the scenario writes itself, which is
    // exactly the hole ADR-211 recorded and declined to fill.
    if (const scene::Composition* comp = const_cast<app::Engine&>(engine).composition()) {
        for (const stage::Staging::PathWriter& w : comp->director().writersOf(path)) {
            Influence i;
            i.kind = Influence::Kind::Staging;
            i.source = w.scenario;
            std::string detail = w.role.empty() ? std::string("scenario") : "role '" + w.role + "'";
            // Said plainly, because the difference decides whether the user should expect to see the
            // value move right now.
            detail += w.running ? ", running" : ", not running";
            if (!w.live) {
                detail += ", declared";
            }
            i.detail = std::move(detail);
            out.push_back(std::move(i));
        }
    }
    for (const app::WorldMacro& m : engine.worldMacros()) {
        for (const app::WorldMacroTarget& t : m.targets) {
            if (t.path == path) {
                Influence i;
                i.kind = Influence::Kind::Macro;
                i.source = m.label.empty() ? m.name : m.label;
                i.detail = "range " + std::to_string(t.min) + ".." + std::to_string(t.max);
                out.push_back(std::move(i));
            }
        }
    }
    return out;
}

// "nodes/<name>/position" -> {"<name>", "position"}. Empty name for anything else.
struct NodeField {
    std::string node;
    std::string field;
};
[[nodiscard]] NodeField nodeFieldOf(const std::string& path) {
    constexpr std::string_view kPrefix = "nodes/";
    if (!path.starts_with(kPrefix)) {
        return {};
    }
    const std::size_t slash = path.rfind('/');
    if (slash == std::string::npos || slash <= kPrefix.size()) {
        return {};
    }
    return {path.substr(kPrefix.size(), slash - kPrefix.size()), path.substr(slash + 1)};
}

[[nodiscard]] bool isTransformField(const std::string& field) {
    return field == "position" || field == "rotation" || field == "scale";
}

} // namespace

std::vector<Influence> influencesOf(app::Engine& engine, const std::string& path) {
    std::vector<Influence> out = directInfluencesOf(engine, path);

    // ---- what the node inherits ----------------------------------------------------------------
    //
    // A node's transform is not the only thing that moves it. Everything in the composition hangs
    // off a root whose rotation integrates `root/rotationSpeed`, and `addDefaultRoutes` wires that
    // to `audio.mid` on **every** composition that does not already route it -- so with music
    // playing, the whole world turns. A node inside a group inherits its group's transform the same
    // way.
    //
    // Asked "why is this moving" about a spinning terrain, this panel answered "nothing modulates
    // this object; its parameters are static". That was *true* -- nothing modulates
    // `nodes/terrain/rotation` -- and completely useless, which is the second time this panel has
    // given that answer about something visibly in motion. The first time it was an entity walking
    // (see the note in `directInfluencesOf`); this is the same miss one level up, and the fix is
    // the same shape: the question is "what can move this", and an ancestor's transform can.
    //
    // Reported with `via` set rather than merged in silently, because the distinction is what the
    // user needs: a route on this node is edited here, and a route on the root is not.
    const NodeField self = nodeFieldOf(path);
    if (self.node.empty() || !isTransformField(self.field)) {
        return out;
    }

    const auto inherit = [&out](std::vector<Influence> more, const std::string& via) {
        for (Influence& i : more) {
            i.via = via;
            out.push_back(std::move(i));
        }
    };

    if (scene::Composition* comp = engine.composition()) {
        // The ancestor chain, nearest first. Bounded by the node count for the same reason
        // `nodeVisible` is: a hand-edited file can describe a parent cycle.
        const scene::CompositionNode* node = comp->findNode(self.node);
        std::size_t guard = 0;
        while (node != nullptr && !node->parent.empty() && guard++ < 1024) {
            const scene::CompositionNode* parent = comp->findNode(node->parent);
            if (parent == nullptr) {
                break;
            }
            const std::string base = "nodes/" + parent->name + "/";
            const std::string via = "parent '" + parent->name + "'";
            for (const char* field : {"position", "rotation", "scale"}) {
                inherit(directInfluencesOf(engine, base + field), via);
            }
            node = parent;
        }
    }

    // The root, which every node is under whether or not it has a parent. `root/impulse` is in the
    // list because it is a transform term too -- a scene that punches on an onset punches here.
    for (const char* rootPath : {"root/rotationSpeed", "root/scale", "root/impulse"}) {
        inherit(directInfluencesOf(engine, rootPath), "the world root");
    }
    return out;
}

void WorldPanel::draw(app::Engine& engine, WorldEditor& editor) {
    drawLayerSelector();
    static constexpr kit::Segment kPages[] = {{"List"}, {"Values"}, {"States"}, {"Direction"}, {"Scenarios"}, {"Macros"}, {"Debug"}};
    ImGui::SetNextItemWidth(-1.0f);
    if (const int pressed = kit::segmented("world-page", kPages, static_cast<int>(std::size(kPages)), static_cast<int>(page), 4); pressed >= 0) {
        page = static_cast<Page>(pressed);
    }
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    switch (page) {
    case Page::List: drawOverview(engine); break;
    case Page::Values: drawInspector(engine, &editor.history()); break;
    case Page::States: drawStates(engine); break;
    case Page::Direction: drawDirector(engine); break;
    case Page::Scenarios: drawScenarios(engine); break;
    case Page::Macros: drawMacros(engine); break;
    case Page::Debug: drawDebugOptions(engine, &editor); break;
    }
}

void WorldPanel::drawLayerSelector() {
    int current = static_cast<int>(layer());
    const char* items[] = {layerLabel(AuthoringLayer::Beginner), layerLabel(AuthoringLayer::Intermediate),
                           layerLabel(AuthoringLayer::Advanced)};
    ImGui::SetNextItemWidth(kit::comboWidth(items));
    if (kit::combo("##layer", &current, items, 3)) {
        setLayer(layerFromIndex(current));
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        tooltip("How many of the values are shown, here and in Inspect");
    }
    ImGui::SameLine();
    kit::searchBox("##find", "Find in the world", find_, sizeof(find_));
}

void WorldPanel::drawOverview(app::Engine& engine) {
    const scene::Scene& s = engine.scene();
    const WorldSelection selection = this->selection(); // ADR-2364: the store's, read once a frame
    struct Row {
        std::string name;
        std::string detail;
        const char* icon = nullptr;
    };
    const auto list = [&](const char* title, WorldSelection::Kind kind, std::vector<Row> rows, bool startsOpen, std::string state = {}) {
        const std::size_t all = rows.size();
        std::erase_if(rows, [&](const Row& r) { return !has(r.name, find_); });
        if (rows.empty() && find_[0] != '\0') {
            return;
        }
        if (kit::beginCard({.id = title,
                            .title = title,
                            .state = {.text = !state.empty() ? std::move(state) : rows.size() == all ? std::to_string(all) : fmt::format("{} of {}", rows.size(), all)},
                            .startsOpen = startsOpen})) {
            if (rows.empty()) {
                kit::muted("None");
            }
            // Only the rows in view: a large world has thousands.
            ImGuiListClipper clip;
            clip.Begin(static_cast<int>(rows.size()), kit::metrics().listRow);
            while (clip.Step()) {
                for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
                    const Row& r = rows[static_cast<std::size_t>(i)];
                    const bool chosen = selection.kind == kind && selection.name == (kind == WorldSelection::Kind::Environment || kind == WorldSelection::Kind::Camera ? std::string() : r.name);
                    if (kit::listRow(r.name.c_str(), {.name = r.name, .detail = r.detail, .chosen = chosen, .first = i == 0, .icon = r.icon}) == kit::kRowPressed) {
                        const bool nameless = kind == WorldSelection::Kind::Environment || kind == WorldSelection::Kind::Camera;
                        this->select(WorldSelection{kind, nameless ? std::string() : r.name});
                    }
                }
            }
        }
        kit::endCard();
    };
    // ADR-387: the composition's own nodes -- the things somebody placed and named. With the list here, "select the tree
    // and open its wind group" is a thing somebody can do without knowing any parameter path, also for a group whose
    // children are what a click in the viewport lands on.
    if (scene::Composition* comp = engine.composition(); comp != nullptr) {
        std::vector<Row> rows;
        for (const auto& node : comp->nodes()) {
            rows.push_back({node->name, scene::nodeKindName(node->kind), kit::icon::kBox});
        }
        list("Objects", WorldSelection::Kind::Node, std::move(rows), true);
    }
    std::vector<Row> rows;
    for (const scene::ProceduralGeometry& pg : s.procedurals) {
        rows.push_back({pg.name, pg.instances.empty() ? std::string() : fmt::format("{} cop{}", pg.instances.size(), pg.instances.size() == 1 ? "y" : "ies")});
    }
    list("Made by rules", WorldSelection::Kind::Procedural, std::move(rows), true);
    rows.clear();
    for (const spatial::FieldSpec& f : s.fields.fields) {
        rows.push_back({f.name, spatial::fieldKindName(f.kind)});
    }
    list("Fields", WorldSelection::Kind::Field, std::move(rows), true);
    if (!s.splines.splines.empty()) {
        rows.clear();
        for (const spatial::Spline& sp : s.splines.splines) {
            rows.push_back({sp.name, {}});
        }
        list("Paths", WorldSelection::Kind::Spline, std::move(rows), false);
    }
    if (!s.sdfs.empty()) {
        rows.clear();
        for (const scene::SdfObject& so : s.sdfs) {
            rows.push_back({so.name, fmt::format("{} parts", so.tree.nodeCount())});
        }
        list("Blended shapes", WorldSelection::Kind::Sdf, std::move(rows), false);
    }
    if (!s.particles.empty()) {
        rows.clear();
        for (const scene::ParticleSystem& ps : s.particles) {
            rows.push_back({ps.name, fmt::format("up to {}", ps.capacity)});
        }
        list("Particles", WorldSelection::Kind::Particles, std::move(rows), false);
    }
    if (!s.materialPrograms.empty()) {
        rows.clear();
        for (const scene::MaterialProgram& mp : s.materialPrograms) {
            rows.push_back({mp.name, fmt::format("{} step{}", mp.ops.size(), mp.ops.size() == 1 ? "" : "s")});
        }
        list("Materials", WorldSelection::Kind::Material, std::move(rows), false);
    }
    const auto& e = s.environment;
    list("Atmosphere", WorldSelection::Kind::Environment,
         {{"Environment", fmt::format("Horizon {:.2f}, seen for {:.0f} m", e.horizonDensity, e.volumeMaxDistance)}}, false,
         fmt::format("Fog {:.4f}", e.volumeDensity));
    list("Camera and light", WorldSelection::Kind::Camera, {{"Camera", {}, kit::icon::kCamera}}, false,
         fmt::format("{} light{}", s.lights.size(), s.lights.size() == 1 ? "" : "s"));
}

void WorldPanel::drawInspector(app::Engine& engine, EditHistory* history) {
    const WorldSelection selection = this->selection(); // ADR-2364: the store's
    if (selection.kind == WorldSelection::Kind::None) {
        kit::muted("Nothing is selected");
        return;
    }
    const std::string prefix = selection.parameterPrefix();
    const char* kind = "";
    switch (selection.kind) {
    case WorldSelection::Kind::None: break;
    case WorldSelection::Kind::Node: kind = "Object"; break;
    case WorldSelection::Kind::Procedural: kind = "Made by rules"; break;
    case WorldSelection::Kind::Field: kind = "Field"; break;
    case WorldSelection::Kind::Spline: kind = "Path"; break;
    case WorldSelection::Kind::Sdf: kind = "Blended shape"; break;
    case WorldSelection::Kind::Particles: kind = "Particles"; break;
    case WorldSelection::Kind::Material: kind = "Material"; break;
    default: break;
    }
    kit::strong(selection.name.empty() ? (selection.kind == WorldSelection::Kind::Camera ? "Camera" : "Environment") : selection.name);
    if (kind[0] != '\0') {
        ImGui::SameLine();
        kit::muted(kind);
    }
    if (selection.kind == WorldSelection::Kind::Procedural) {
        for (const scene::ProceduralGeometry& pg : engine.scene().procedurals) {
            if (pg.name != selection.name) {
                continue;
            }
            if (kit::beginCard({.id = "About", .title = "About", .state = {.text = fmt::format("{} copies", pg.instances.size())}, .startsOpen = false})) {
                kit::textRow("Copies", std::to_string(pg.instances.size()));
                kit::textRow("Steps", std::to_string(pg.pointOps.size()));
                kit::textRow("From", fmt::format("{:.1f}, {:.1f}, {:.1f}", pg.boundsMin.x, pg.boundsMin.y, pg.boundsMin.z));
                kit::textRow("To", fmt::format("{:.1f}, {:.1f}, {:.1f}", pg.boundsMax.x, pg.boundsMax.y, pg.boundsMax.z));
                if (!pg.effectors.empty() && kit::cardPart("Effectors", "Moved by fields", {.text = std::to_string(pg.effectors.size())}, true)) {
                    for (std::size_t i = 0; i < pg.effectors.size(); ++i) {
                        const spatial::Effector& e = pg.effectors[i];
                        const std::string what = fmt::format("{}, {}, {:.2f}{}", spatial::effectorOpName(e.op), spatial::effectorBlendName(e.blend), e.strength, e.enabled ? "" : ", off");
                        kit::listRow(("effector" + std::to_string(i)).c_str(), {.name = e.field, .detail = what, .first = i == 0, .tone = e.enabled ? kit::Tone::Plain : kit::Tone::Muted});
                    }
                }
                if (!pg.cloud.attributes.buffers().empty() && kit::cardPart("Attributes", "What each copy carries", {.text = std::to_string(pg.cloud.attributes.buffers().size())})) {
                    bool first = true;
                    for (const spatial::AttributeBuffer& b : pg.cloud.attributes.buffers()) {
                        const spatial::AttributeStats st = spatial::attributeStats(b);
                        kit::listRow(("attribute" + b.name).c_str(), {.name = b.name, .detail = fmt::format("{:.2f} to {:.2f}, {:.2f}", st.min.x, st.max.x, st.mean.x), .first = first,
                                                                      .tooltip = "Lowest, highest and the middle of them"});
                        first = false;
                    }
                }
            }
            kit::endCard();
            drawGeneratorSection(engine, pg);
            drawDeformerStack(engine, pg, history);
            break;
        }
    }
    // ADR-1117: a generator node picked in the viewport shows its generator section too.
    if (selection.kind == WorldSelection::Kind::Node) {
        for (const scene::ProceduralGeometry& pg : engine.scene().procedurals) {
            if (pg.name == selection.name && pg.isGenerator()) {
                drawGeneratorSection(engine, pg);
                break;
            }
        }
    }
    // ADR-375: creating a wind body, not just tuning one. Without this, `windAuthored` could only be set by
    // hand-editing the scene file. Offered for the selected group only: how hard one object answers the air is a
    // property of that object, and the group's own "wind" rows appear below once it has a body. A new body starts at
    // strength 1, not 0 -- somebody who presses this means it to do something.
    if (selection.kind == WorldSelection::Kind::Node) {
        if (scene::Composition* comp = engine.composition(); comp != nullptr) {
            for (const auto& node : comp->nodes()) {
                if (node->name != selection.name || node->kind != scene::NodeKind::Group || node->windAuthored) {
                    continue;
                }
                if (kit::button("Move it in the wind", {.icon = kit::icon::kAdd})) {
                    if (EditCommand given = giveWindBody(engine, node->name); history != nullptr) {
                        history->push(std::move(given));
                    }
                }
                break;
            }
        }
    }
    // ADR-387: the selected object's own controls, editable, grouped by the sub-prefix the
    // registration already gives them -- `nodes/<n>/wind/strength` sits under "wind", and every
    // node that declares a wind body gets that group for free. Nothing here knows the name of any
    // scene, any node or any effect: the grouping is read off the paths.
    //
    // One card per prefix, drawn by one rule (`ui::inspectorPlace`): the selection's own prefix
    // under "Values", and -- for a node a character drives -- the character's under a heading of
    // its own (below).
    bool anyValue = false;
    const auto drawSection = [&](const std::string& sectionPrefix, const std::string& title) {
        std::vector<params::IParameter*> plain;
        std::vector<std::string> groupOrder;
        std::unordered_map<std::string, std::vector<params::IParameter*>> groups;
        std::unordered_map<const params::IParameter*, std::size_t> cuts;
        for (params::IParameter* param : engine.params().ordered()) {
            if (!param->flags().exposed || !detail::pathStartsWith(param->path(), sectionPrefix)) {
                continue;
            }
            if (!shows(param->path())) {
                continue;
            }
            const ui::InspectorPlace place = ui::inspectorPlace(param->path(), sectionPrefix);
            if (find_[0] != '\0' && !has(param->label(), find_) && !has(std::string_view(param->path()).substr(sectionPrefix.size()), find_)) {
                continue;
            }
            cuts[param] = place.cut;
            if (place.heading.empty()) {
                plain.push_back(param);
                continue;
            }
            // ADR-421: the deformer stack has its own editor above, which draws these same
            // parameters labelled by the kind that owns them. Only suppressed for a procedural,
            // because that is the only owner of the prefix.
            if (place.heading == "deform" && selection.kind == WorldSelection::Kind::Procedural) {
                continue;
            }
            auto [it, inserted] = groups.try_emplace(place.heading);
            if (inserted) {
                groupOrder.push_back(place.heading);
            }
            it->second.push_back(param);
        }
        if (plain.empty() && groupOrder.empty()) {
            return;
        }
        anyValue = true;
        ImGui::PushID(sectionPrefix.c_str());
        const auto row = [&](params::IParameter* param) {
            ImGui::PushID(param->path().c_str());
            // The path below the heading, its leaf said in words where the parameter was given a
            // label for what the viewer sees (ADR-905: `fungi/light wave`, not
            // `fungi/emissiveFieldAmount`).
            const std::string rel = ui::inspectorRowLabel(param->path(), cuts[param], param->label());
            drawParameterValue(engine, *param, rel.c_str());
            if (const kit::MenuLook look; ImGui::BeginPopupContextItem("reset")) {
                if (ImGui::MenuItem("Reset to default")) {
                    engine.resetAuthoredToDefaultWithoutUndo(*param);
                }
                if (ImGui::MenuItem("Key at current time")) {
                    engine.recordKey(param->path());
                }
                ImGui::EndPopup();
            }
            ImGui::PopID();
        };
        if (kit::beginCard({.id = "values", .title = title})) {
            for (params::IParameter* param : plain) {
                row(param);
            }
            for (const std::string& group : groupOrder) {
                if (!kit::cardPart(group.c_str(), edit::groupTitle(sectionPrefix + group), {.text = std::to_string(groups[group].size())}, true)) {
                    continue;
                }
                for (params::IParameter* param : groups[group]) {
                    row(param);
                }
            }
        }
        kit::endCard();
        ImGui::PopID();
    };
    drawSection(prefix, "Values");
    // ADR-907: a character's own controls, when the node it drives is the selection. Clicking an
    // alien or a cow selects its node, whose `nodes/<n>/` prefix is a transform; how it walks, turns,
    // pauses and chooses where to go -- its behaviours (`wander`, `decide` and each considerer), its
    // `gait`, its senses -- is registered under `entity/<name>/` and was in another panel only.
    if (selection.kind == WorldSelection::Kind::Node) {
        if (const scene::Composition* comp = engine.composition()) {
            for (const auto& entity : comp->entityWorld().entities()) {
                if (entity != nullptr && entity->desc().driven() == selection.name) {
                    drawSection(ui::entityInspectorPrefix(entity->name()),
                                fmt::format("How {} moves and behaves", entity->name()));
                }
            }
        }
    }
    if (!anyValue && find_[0] != '\0') {
        kit::muted("No value has that in its name");
    }

    // ADR-702: the selected owner's effect stack. The same section for every owner; which owner a
    // selection is, is the only thing decided here. The other selection kinds (a procedural, a
    // field, a spline...) are not effect owners, so they get no section rather than an empty one.
    if (scrollToEffects) {
        ImGui::SetScrollHereY(0.0f);
        scrollToEffects = false;
    }
    const auto effects = [&](const world::EffectOwner& owner) {
        if (kit::beginCard({.id = "Effects", .folds = false})) {
            effects_.draw(engine, owner, history);
        }
        kit::endCard();
    };
    switch (selection.kind) {
    case WorldSelection::Kind::Environment:
        effects(world::EffectOwner::world());
        drawFrameEcho(engine);
        break;
    case WorldSelection::Kind::Node:
        effects(world::EffectOwner::entity(selection.name));
        break;
    case WorldSelection::Kind::Camera:
        effects(world::EffectOwner::camera());
        break;
    default:
        break;
    }

    // Why is this moving? The timeline, routes and state changes, including the ones that move this object by moving
    // what it hangs off.
    if (kit::beginCard({.id = "Moved by", .title = "Moved by"})) {
        bool any = false;
        for (params::IParameter* param : engine.params().ordered()) {
            if (!detail::pathStartsWith(param->path(), prefix)) {
                continue;
            }
            const auto influences = influencesOf(engine, param->path());
            if (influences.empty()) {
                continue;
            }
            any = true;
            const std::string rel = param->path().substr(prefix.size());
            if (!kit::cardPart(param->path().c_str(), kit::readableLabel(rel, param->path()),
                               {.text = fmt::format("{:.3f}, now {:.3f}", param->baseComponent(0), param->finalComponent(0)), .tooltip = "As set, and as it is now"}, true)) {
                continue;
            }
            ImGui::PushID(param->path().c_str());
            for (std::size_t n = 0; n < influences.size(); ++n) {
                const Influence& i = influences[n];
                const char* what = "";
                switch (i.kind) {
                case Influence::Kind::Route: what = "Route"; break;
                case Influence::Kind::Timeline: what = "Timeline"; break;
                case Influence::Kind::Cue: what = "Cue"; break;
                case Influence::Kind::State: what = "State"; break;
                case Influence::Kind::Macro: what = "Macro"; break;
                case Influence::Kind::Entity: what = "Character"; break;
                case Influence::Kind::Staging: what = "Scenario"; break;
                case Influence::Kind::Palette: what = "Palette"; break;
                case Influence::Kind::Crowd: what = "Crowd"; break;
                }
                const bool route = i.kind == Influence::Kind::Route;
                // What it comes through goes first, because it is the answer: this object is moving because something
                // above it is.
                const std::string name = i.via.empty() ? i.source : fmt::format("{}: {}", i.via, i.source);
                const std::string detail = route ? fmt::format("{} {:+.3f}", what, i.value) : std::string(what);
                const std::string tip = fmt::format("{}\n{}{}", name, i.detail, route ? "\nOpens it in Modulation" : "");
                if (kit::listRow(std::to_string(n).c_str(), {.name = name, .detail = detail, .first = n == 0, .tooltip = tip.c_str()}) == kit::kRowPressed && route) {
                    // It takes you to the thing you would have gone looking for (ADR-211).
                    focusRouteSource = i.routeSource;
                    focusRouteTarget = i.routeTarget;
                }
            }
            ImGui::PopID();
        }
        if (!any) {
            kit::muted("Nothing");
        }
    }
    kit::endCard();
}

// ADR-421. The deformer stack, as a stack: an ordered, eight-slot, GPU-evaluated, serialised list. Each slot is headed
// by what it is ("1. Twist"), because `1/amount` among the other values says nothing.
//
// Two rules shape what is drawn. Only the leaves the kind's arithmetic reads (`ui::deformerRowsFor`), because
// registration writes the same nine leaves for every slot and a Bend's registered `speed` moves nothing. And every leaf
// comes from that one table, which `test_deformer_panel.cpp` holds against what the object really registers (ADR-382).
void WorldPanel::drawDeformerStack(app::Engine& engine, const scene::ProceduralGeometry& object, EditHistory* history) {
    const bool open = kit::beginCard({.id = "Deformers", .title = "Bent and twisted", .state = {.text = std::to_string(object.deformers.size())}});
    if (open) {
        drawDeformers(engine, object, history);
    }
    kit::endCard();
}

void WorldPanel::drawDeformers(app::Engine& engine, const scene::ProceduralGeometry& object, EditHistory* history) {
    scene::Composition* composition = engine.composition();
    const std::string prefix = "procedural/" + object.name + "/";
    if (!deformerStatus_.empty()) {
        kit::cardNote(kit::Tone::Bad, deformerStatus_);
    }

    // Every structural edit goes through here: it rewrites the authored stack and re-registers, so
    // the `deform/<n>/*` paths describe the stack that is actually there. Per ADR-387, a parameter
    // path is storage, a project's `parameters` block and a route target at once -- so a slot that
    // moved and did not take its paths with it would leave three things pointing at the wrong
    // deformer, silently.
    const auto commit = [&](std::vector<scene::Deformer> next) {
        if (composition == nullptr) {
            return;
        }
        auto made = setDeformers(engine, object.name, std::move(next));
        if (!made) {
            deformerStatus_ = made.error().message;
            return;
        }
        deformerStatus_.clear();
        if (history != nullptr && !deformerDrag_.open()) {
            history->push(std::move(*made));
        }
    };
    // A number under the mouse writes the stack every frame it moves: one step, from the first write to the release.
    if (deformerDrag_.open() && !ImGui::IsAnyItemActive()) {
        EditCommand dragged = deformerDrag_.finish(engine, "Change the deformers of " + object.name);
        if (history != nullptr) {
            history->push(std::move(dragged));
        }
    }
    const auto dragging = [&] {
        if (!deformerDrag_.open()) {
            deformerDrag_.begin(engine);
        }
    };

    // True when the stack was replaced: what is being walked is gone.
    const auto drawSlot = [&](std::size_t slot) -> bool {
        const scene::Deformer& d = object.deformers[slot];
        const auto changed = [&](auto&& change) {
            std::vector<scene::Deformer> next = object.deformers;
            change(next);
            commit(std::move(next));
            return true;
        };
        const auto with = [&](auto&& change) { return changed([&](std::vector<scene::Deformer>& next) { change(next[slot]); }); };

        const kit::RowMark remove{.id = "Remove", .glyph = kit::icon::kTrash, .tooltip = "Remove"};
        bool removed = false;
        const bool open = kit::cardPart("slot", fmt::format("{}. {}", slot + 1, named(scene::deformerKindName(d.kind))),
                                        {.text = d.enabled ? "" : "Off"}, true, &remove, &removed);
        if (removed) {
            return changed([&](std::vector<scene::Deformer>& next) { next.erase(next.begin() + static_cast<std::ptrdiff_t>(slot)); });
        }
        if (!open) {
            return false;
        }

        // `enabled` is an ordinary registered parameter, so it is keyable and modulatable like
        // anything else and does NOT go through `commit`. Muting a deformer is a performance and an
        // animation gesture, not a structural one.
        if (params::IParameter* p = engine.params().find(prefix + "deform/" +
                                                         std::to_string(slot + 1) + "/enabled")) {
            drawParameterValue(engine, *p, "on");
        }
        // A twist then a bend is not a bend then a twist.
        (void)kit::fieldRow("Order");
        if (kit::iconButton("up", kit::icon::kUp, "Earlier", slot > 0 ? session::Gate::ok() : session::Gate{session::GateState::Disabled, "It is the first.", {}})) {
            return changed([&](std::vector<scene::Deformer>& next) { std::swap(next[slot - 1], next[slot]); });
        }
        ImGui::SameLine(0.0f, 4.0f);
        if (kit::iconButton("down", kit::icon::kDown, "Later", slot + 1 < object.deformers.size() ? session::Gate::ok() : session::Gate{session::GateState::Disabled, "It is the last.", {}})) {
            return changed([&](std::vector<scene::Deformer>& next) { std::swap(next[slot], next[slot + 1]); });
        }

        // Kind and space are structural: registration labels every leaf by kind and
        // `applyProceduralParameters` reads both off the rest copy every frame.
        int kindIndex = 0;
        std::vector<std::string> kindWords;
        for (std::size_t k = 0; k < std::size(kDeformerKinds); ++k) {
            kindWords.push_back(named(scene::deformerKindName(kDeformerKinds[k])));
            if (kDeformerKinds[k] == d.kind) {
                kindIndex = static_cast<int>(k);
            }
        }
        std::vector<const char*> kindNames;
        for (const std::string& w : kindWords) {
            kindNames.push_back(w.c_str());
        }
        if (pickRow("Kind", &kindIndex, kindNames)) {
            return with([&](scene::Deformer& n) { n.kind = kDeformerKinds[static_cast<std::size_t>(kindIndex)]; });
        }
        static const char* const kSpaceNames[] = {"The object", "The world"};
        int spaceIndex = d.space == scene::DeformSpace::World ? 1 : 0;
        if (pickRow("Stays with", &spaceIndex, kSpaceNames,
                    "The object: it travels with it.\nThe world: the object moves through it as it travels.")) {
            return with([&](scene::Deformer& n) { n.space = spaceIndex == 1 ? scene::DeformSpace::World : scene::DeformSpace::Local; });
        }

        // The kind's own numbers, from the one table the test also reads.
        for (const DeformerRow& r : deformerRowsFor(d.kind)) {
            params::IParameter* p = engine.params().find(deformerParameterPath(prefix, slot, r.leaf));
            if (p == nullptr) {
                // Never silent. A leaf this table names and registration does not produce is the
                // empty-box defect, and the panel says so rather than drawing nothing (ADR-375).
                kit::textRow(named(r.label), "Not there", kit::Tone::Warning);
                continue;
            }
            drawParameterValue(engine, *p, std::string(r.label).c_str());
            if (!r.tip.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                tooltipUnformatted(std::string(r.tip).c_str());
            }
        }

        // One of the scene's own things by its name, so a typo can't look like something nobody made yet.
        const auto pickName = [&](const char* label, const std::vector<std::string>& names, const std::string& now, std::string& out) {
            std::vector<const char*> labels{"None"};
            int current = 0;
            for (std::size_t i = 0; i < names.size(); ++i) {
                labels.push_back(names[i].c_str());
                if (names[i] == now) {
                    current = static_cast<int>(i) + 1;
                }
            }
            std::string dead;
            if (!now.empty() && current == 0) {
                dead = now + " (not in this scene)";
                labels.push_back(dead.c_str());
                current = static_cast<int>(labels.size()) - 1;
            }
            if (pickRow(label, &current, labels)) {
                out = (current > 0 && current <= static_cast<int>(names.size())) ? names[static_cast<std::size_t>(current) - 1] : std::string();
                return true;
            }
            if (!dead.empty()) {
                kit::cardNote(kit::Tone::Warning, now + " is not in this scene, so this does nothing.");
            }
            return false;
        };

        // The per-kind fields registration does not cover: a wave's push direction, a noise's axes and seed, the field or
        // the path it follows.
        switch (d.kind) {
        case scene::DeformerKind::Sine: {
            glm::vec3 v = d.displacementAxis;
            (void)kit::fieldRow("Pushes along");
            const bool moved = kit::numbers("##pushes", &v.x, 3, -1.0f, 1.0f, "%.2f", 0.01f);
            kit::rowTip("Which way it moves things. The axis above is the way the wave travels: across it for a wave, along it for a squeeze.");
            if (moved) {
                dragging();
                return with([&](scene::Deformer& n) { n.displacementAxis = v; });
            }
            break;
        }
        case scene::DeformerKind::Noise: {
            glm::vec3 m = d.axisMask;
            (void)kit::fieldRow("Along");
            const bool moved = kit::numbers("##along", &m.x, 3, 0.0f, 1.0f, "%.2f", 0.01f);
            kit::rowTip("How far it moves things along x, y and z. 1, 0, 1 leaves the height alone.");
            if (moved) {
                dragging();
                return with([&](scene::Deformer& n) { n.axisMask = m; });
            }
            int seed = static_cast<int>(d.seed);
            (void)kit::fieldRow("Seed");
            if (kit::number("##seed", &seed, 0, 1000000)) {
                dragging();
                return with([&](scene::Deformer& n) { n.seed = static_cast<std::uint32_t>(std::max(seed, 0)); });
            }
            break;
        }
        case scene::DeformerKind::Field:
        case scene::DeformerKind::Streamline: { // ADR-1181: a streamline names its vector field the same way
            std::vector<std::string> names;
            for (const spatial::FieldSpec& f : engine.scene().fields.fields) {
                names.push_back(f.name);
            }
            std::string chosen;
            if (pickName("Field", names, d.field, chosen)) {
                return with([&](scene::Deformer& n) { n.field = chosen; });
            }
            if (d.kind == scene::DeformerKind::Streamline) {
                if (object.source.kind != scene::PrimitiveKind::Fiber) {
                    kit::cardNote(kit::Tone::Warning, "A streamline bends fibers, and this object is not made of them, so it does nothing.");
                }
                break;
            }
            bool alongNormal = d.alongNormal;
            if (kit::checkRow("Push outward", &alongNormal, "A field of single numbers pushes straight out of the surface")) {
                return with([&](scene::Deformer& n) { n.alongNormal = alongNormal; });
            }
            break;
        }
        case scene::DeformerKind::Path: {
            std::vector<std::string> names;
            for (const spatial::Spline& sp : engine.scene().splines.splines) {
                names.push_back(sp.name);
            }
            std::string chosen;
            if (pickName("Path", names, d.spline, chosen)) {
                return with([&](scene::Deformer& n) { n.spline = chosen; });
            }
            // World-space Path deformers are skipped by the implementation (`scene/procedural.hpp`'s note).
            if (d.space == scene::DeformSpace::World) {
                kit::cardNote(kit::Tone::Warning, "A path only works when it stays with the object, so this does nothing.");
            }
            break;
        }
        case scene::DeformerKind::Bend:
        case scene::DeformerKind::Twist:
        case scene::DeformerKind::Displacement:
        case scene::DeformerKind::Hinge:
        case scene::DeformerKind::Blocks:
            break;
        }
        return false;
    };
    for (std::size_t slot = 0; slot < object.deformers.size(); ++slot) {
        ImGui::PushID(static_cast<int>(slot));
        const bool replaced = drawSlot(slot);
        ImGui::PopID();
        if (replaced) {
            return;
        }
    }

    // Adding. Capped at `kMaxDeformers`, and the button says so.
    const session::Gate can = object.deformers.size() >= static_cast<std::size_t>(scene::kMaxDeformers)
                                  ? session::Gate{session::GateState::Disabled, fmt::format("{} is the most there can be.", scene::kMaxDeformers), {}}
                                  : session::Gate::ok();
    if (kit::button("Add deformer", {.icon = kit::icon::kAdd}, can)) {
        ImGui::OpenPopup("adddeform");
    }
    if (const kit::MenuLook look; ImGui::BeginPopup("adddeform")) {
        for (const scene::DeformerKind kind : kDeformerKinds) {
            if (!ImGui::MenuItem(named(scene::deformerKindName(kind)).c_str())) {
                continue;
            }
            std::vector<scene::Deformer> next = object.deformers;
            scene::Deformer add;
            add.kind = kind;
            // A deformer added at amount 0 is the thing ADR-360 shipped by mistake and the owner
            // reported as "it looks unchanged". Somebody who presses Add means it to do something,
            // so each kind starts at a value that is visible and small. `setNodeWindBody` made the
            // same decision for the same reason.
            switch (kind) {
            case scene::DeformerKind::Bend: add.amount = 0.05f; add.falloff = 1.0f; break;
            case scene::DeformerKind::Twist: add.amount = 0.25f; break;
            case scene::DeformerKind::Sine:
                add.amount = 0.1f;
                add.frequency = 1.0f;
                add.displacementAxis = glm::vec3(1.0f, 0.0f, 0.0f);
                break;
            case scene::DeformerKind::Noise: add.amount = 0.1f; add.scale = 0.5f; break;
            case scene::DeformerKind::Displacement: add.amount = 0.1f; add.scale = 0.5f; break;
            case scene::DeformerKind::Field: add.amount = 1.0f; break;
            case scene::DeformerKind::Path: add.amount = 1.0f; break;
            case scene::DeformerKind::Streamline: add.amount = 2.0f; add.space = scene::DeformSpace::World; break;
            case scene::DeformerKind::Hinge: add.amount = 0.2f; add.falloff = 0.1f; add.frequency = 0.05f; break;
            case scene::DeformerKind::Blocks:
                add.amount = 0.05f; add.falloff = 0.3f; add.frequency = 6.0f; add.scale = 2.0f;
                add.displacementAxis = glm::vec3(1.0f, 0.0f, 0.0f);
                break;
            }
            next.push_back(add);
            commit(std::move(next));
            break;
        }
        ImGui::EndPopup();
    }
}

void WorldPanel::drawStates(app::Engine& engine) {
    app::StateMachine& machine = engine.states();
    const std::string now = machine.transitioning() ? "Going to " + machine.pending() : machine.current().empty() ? std::string("None") : "Now: " + machine.current();
    if (kit::beginCard({.id = "Scene states", .title = "Scene states", .state = {.text = now}})) {
        if (machine.transitioning()) {
            kit::meter(machine.progress());
        }
        if (machine.states.empty()) {
            kit::muted("None");
        }
        std::optional<std::size_t> removed;
        for (std::size_t i = 0; i < machine.states.size(); ++i) {
            const app::SceneState& s = machine.states[i];
            ImGui::PushID(static_cast<int>(i));
            const bool armed = stateRemove_ == s.name;
            const kit::RowMark marks[] = {
                {.id = "Go", .glyph = kit::icon::kPlay, .tooltip = "Change over to it"},
                {.id = "Snap", .glyph = kit::icon::kStepForward, .tooltip = "Go to it at once"},
                {.id = "Edit", .glyph = kit::icon::kEdit, .tooltip = "Change it"},
                {.id = "Remove", .glyph = kit::icon::kTrash, .tooltip = armed ? "Click again to remove it" : "Remove"},
            };
            const int pressed = kit::listRow("state", {.name = s.name, .detail = armed ? "Remove it?" : "", .chosen = machine.current() == s.name, .first = i == 0}, marks);
            if (pressed >= 0 && pressed != 3) {
                stateRemove_.clear();
            }
            if (pressed == 0) {
                engine.goToState(s.name);
            } else if (pressed == 1) {
                engine.goToState(s.name, true);
            } else if (pressed == 2 || pressed == kit::kRowPressed) {
                stateEdited_ = stateEdited_ == s.name ? std::string() : s.name;
            } else if (pressed == 3) {
                if (armed) {
                    removed = i;
                }
                stateRemove_ = armed ? std::string() : s.name;
            }
            ImGui::PopID();
        }
        if (removed) {
            machine.states.erase(machine.states.begin() + static_cast<std::ptrdiff_t>(*removed));
        }
    }
    kit::endCard();

    if (app::SceneState* edited = stateEdited_.empty() ? nullptr : machine.find(stateEdited_); edited != nullptr) {
        app::SceneState& s = *edited;
        ImGui::PushID(s.name.c_str());
        if (kit::beginCard({.id = "edited", .title = s.name, .state = {.text = secondsText(s.transition.seconds)}})) {
            kit::textRow("Preset", s.preset.empty() ? "None" : s.preset);
            float seconds = static_cast<float>(s.transition.seconds);
            if (kit::sliderRow("Change over", &seconds, 0.0f, 30.0f, "%.2f s")) {
                s.transition.seconds = static_cast<double>(seconds);
            }
            int easing = static_cast<int>(s.transition.easing);
            static const char* const easings[] = {"Even", "Smooth", "Slow start", "Slow end", "Slow at both ends", "Curve"};
            if (pickRow("How", &easing, easings)) {
                s.transition.easing = static_cast<app::TransitionEasing>(easing);
            }
            int quantize = static_cast<int>(s.transition.quantize);
            static const char* const quantizes[] = {"At once", "On the beat", "On the bar"};
            if (pickRow("Starts", &quantize, quantizes)) {
                s.transition.quantize = static_cast<app::TransitionQuantize>(quantize);
            }
            if (!s.triggers.empty() && kit::cardPart("triggers", "Starts by itself", {.text = std::to_string(s.triggers.size())}, true)) {
                for (std::size_t t = 0; t < s.triggers.size(); ++t) {
                    app::StateTrigger& trig = s.triggers[t];
                    std::string detail;
                    if (!trig.signal.empty()) {
                        detail = fmt::format("{} {} {:.2f}{}", trig.signal, trig.falling ? "below" : "over", trig.threshold, trig.hold ? ", while it is" : "");
                    } else if (trig.kind == app::TriggerKind::Elapsed) { // ADR-1164
                        detail = fmt::format("after {:.1f} s", trig.threshold);
                    } else if (trig.kind == app::TriggerKind::Beat || trig.kind == app::TriggerKind::Bar) {
                        detail = "every " + std::to_string(trig.every);
                    }
                    if (!trig.fromState.empty()) {
                        detail += (detail.empty() ? "from " : ", from ") + trig.fromState;
                    }
                    kit::listRow(("trigger" + std::to_string(t)).c_str(), {.name = named(app::triggerKindName(trig.kind)), .detail = detail, .first = t == 0, .ticked = &trig.enabled});
                }
            }
        }
        kit::endCard();
        ImGui::PopID();
    }

    if (kit::beginCard({.id = "New state", .title = "New state"})) {
        (void)kit::fieldRow("Name");
        ImGui::InputText("##name", stateName_, sizeof(stateName_));
        const auto& presets = engine.presets().presets();
        std::vector<const char*> names;
        names.reserve(presets.size());
        for (const auto& p : presets) {
            names.push_back(p.name.c_str());
        }
        if (!names.empty()) {
            statePreset_ = std::clamp(statePreset_, 0, static_cast<int>(names.size()) - 1);
            (void)pickRow("Preset", &statePreset_, names);
        } else {
            kit::textRow("Preset", "None kept yet", kit::Tone::Muted);
        }
        kit::sliderRow("Change over", &stateSeconds_, 0.0f, 30.0f, "%.2f s");
        const auto add = [&](const std::string& preset) {
            app::SceneState s;
            s.name = stateName_;
            s.preset = preset;
            s.transition.seconds = static_cast<double>(stateSeconds_);
            machine.states.push_back(std::move(s));
        };
        const session::Gate unnamed{session::GateState::Disabled, "It needs a name.", {}};
        const session::Gate none{session::GateState::Disabled, "There is no preset to use yet.", {}};
        const bool isNamed = stateName_[0] != '\0';
        if (kit::button("Add state", {}, !isNamed ? unnamed : names.empty() ? none : session::Gate::ok())) {
            add(names[static_cast<std::size_t>(statePreset_)]);
        }
        ImGui::SameLine();
        if (kit::button("Keep the look too", {.tooltip = "Keeps every value as it is now as a preset of that name, and makes a state of it"}, isNamed ? session::Gate::ok() : unnamed)) {
            engine.storePreset(stateName_);
            add(stateName_);
        }
    }
    kit::endCard();
}

void WorldPanel::drawMacros(app::Engine& engine) {
    auto& macros = engine.worldMacros();
    std::string removed;
    for (std::size_t i = 0; i < macros.size(); ++i) {
        app::WorldMacro& m = macros[i];
        const std::string& title = m.label.empty() ? m.name : m.label;
        if (!has(title, find_)) {
            continue;
        }
        ImGui::PushID(static_cast<int>(i));
        params::IParameter* knob = engine.params().find("macros/" + m.name);
        float value = knob != nullptr ? knob->baseComponent(0) : m.defaultValue;
        if (kit::beginCard({.id = "macro", .title = title, .state = {.text = fmt::format("{:.2f}", value)}})) {
            if (kit::sliderRow("Amount", &value, 0.0f, 1.0f) && knob != nullptr) {
                engine.setAuthoredBaseWithoutUndo(*knob, 0, value);
            }
            if (kit::cardPart("targets", "Moves", {.text = std::to_string(m.targets.size())})) {
                targetRows(m.targets);
                (void)kit::fieldRow("Value");
                ImGui::InputText("##path", macroTargetPath_, sizeof(macroTargetPath_));
                kit::sliderRow("At 0", &macroTargetMin_, -20.0f, 20.0f);
                kit::sliderRow("At 1", &macroTargetMax_, -20.0f, 20.0f);
                const session::Gate can = macroTargetPath_[0] == '\0' ? session::Gate{session::GateState::Disabled, "It needs a value to move.", {}}
                                          : engine.params().find(macroTargetPath_) == nullptr
                                              ? session::Gate{session::GateState::Disabled, "There is no value of that name.", {}}
                                              : session::Gate::ok();
                if (kit::button("Add", {.icon = kit::icon::kAdd}, can)) {
                    app::WorldMacroTarget t;
                    t.path = macroTargetPath_;
                    t.min = macroTargetMin_;
                    t.max = macroTargetMax_;
                    app::WorldMacro updated = m;
                    updated.targets.push_back(std::move(t));
                    engine.setWorldMacro(updated);
                }
            }
            if (kit::button("Remove", {.icon = kit::icon::kTrash})) {
                removed = m.name;
            }
        }
        kit::endCard();
        ImGui::PopID();
    }
    if (!removed.empty()) {
        engine.removeWorldMacro(removed);
    }
    if (kit::beginCard({.id = "New macro", .title = "New macro"})) {
        (void)kit::fieldRow("Name");
        ImGui::InputText("##macro-name", macroName_, sizeof(macroName_));
        if (kit::button("Add macro", {.icon = kit::icon::kAdd},
                        macroName_[0] != '\0' ? session::Gate::ok() : session::Gate{session::GateState::Disabled, "It needs a name.", {}})) {
            app::WorldMacro m;
            m.name = macroName_;
            m.label = macroName_;
            engine.setWorldMacro(std::move(m));
        }
    }
    kit::endCard();
}

// The staging director's own state, as distinct from `app::WorldDirector`'s artistic knobs below
// (two unrelated things called "director"; see `src/stage/staging.hpp`). ADR-385: the brief asked
// for an overlay that could diagnose a sequencing bug, and the list it gave -- state, time, world
// position, velocity, beam state, abduction state, lift and fade progress -- is exactly what
// `Staging::sequenceStates()` publishes. Read-only: this page reports the frame and never steers it.
void WorldPanel::drawScenarios(app::Engine& engine) {
    scene::Composition* comp = engine.composition();
    const auto* states = comp == nullptr ? nullptr : &comp->director().sequenceStates();
    if (states == nullptr || states->empty()) {
        kit::muted("No scenarios in this world");
        return;
    }
    for (const stage::Staging::SequenceState& st : *states) {
        if (!has(st.scenario, find_)) {
            continue;
        }
        kit::Heading state{.text = "Not running"};
        if (st.running) {
            state = st.gated ? kit::Heading{.text = "Waiting", .tone = kit::Tone::Warning} : kit::Heading{.text = st.beat, .dot = 1};
        }
        if (kit::beginCard({.id = st.scenario.c_str(), .title = st.scenario, .state = state})) {
            if (st.running) {
                kit::textRow("Beat", st.beat.empty() ? "None" : fmt::format("{}, for {}", st.beat, secondsText(st.time - st.beatStart)));
            }
            if (st.running && st.gated) {
                kit::textRow("Waits for", st.gatedOn, kit::Tone::Warning);
            }
            kit::textRow("Round", st.maxCycles > 0 ? fmt::format("{} of {}", st.cycle + 1, st.maxCycles) : std::to_string(st.cycle + 1));
            kit::textRow("Time", fmt::format("{:.3f} s", st.time));
            for (std::size_t i = 0; st.running && i < st.cues.size(); ++i) {
                const stage::Staging::CueState& c = st.cues[i];
                ImGui::PushID(static_cast<int>(i));
                const std::string who = c.role.empty() ? c.entity : c.entity.empty() ? c.role : c.role + ": " + c.entity;
                if (kit::cardPart("cue", who.empty() ? "Everyone" : who, {.text = c.done ? "Done" : fmt::format("{}, {} of {}", c.step, c.index + 1, c.steps)}, true)) {
                    if (!c.done) {
                        (void)kit::fieldRow("Progress");
                        if (c.duration > 0.0) {
                            kit::meter(c.progress, fmt::format("{:.2f}/{:.2f} s", c.elapsed, c.duration));
                        } else {
                            ImGui::AlignTextToFramePadding();
                            kit::monoText(secondsText(c.elapsed));
                        }
                    }
                    kit::textRow("Place", fmt::format("{:.2f}, {:.2f}, {:.2f}", c.position.x, c.position.y, c.position.z));
                    // The number `BeatDesc::stillRoles` waits for, in the place somebody would look to find out why a
                    // beat is waiting.
                    kit::textRow("Speed", fmt::format("{:.3f} m/s", c.speed));
                }
                ImGui::PopID();
            }
        }
        kit::endCard();
    }
}

void WorldPanel::drawDirector(app::Engine& engine) {
    const app::WorldDirector& director = engine.director();
    if (kit::beginCard({.id = "Direction", .title = director.mappings.empty() ? std::string_view("Direction") : std::string_view(director.name),
                        .state = {.text = director.mappings.empty() ? "None" : std::to_string(director.mappings.size())}})) {
        if (director.mappings.empty()) {
            kit::muted("This world has none");
        }
        for (const app::DirectorMapping& mapping : director.mappings) {
            const char* name = app::directorKnobName(mapping.knob);
            params::IParameter* knob = engine.params().find(std::string("macros/") + name);
            if (knob == nullptr) {
                continue;
            }
            ImGui::PushID(name);
            float value = knob->baseComponent(0);
            if (kit::sliderRow(named(name).c_str(), &value, 0.0f, 1.0f, "%.2f", app::directorKnobDescription(mapping.knob))) {
                engine.setAuthoredBaseWithoutUndo(*knob, 0, value);
            }
            if (!mapping.targets.empty() && kit::cardPart("targets", "What it moves", {.text = std::to_string(mapping.targets.size())})) {
                targetRows(mapping.targets);
            }
            ImGui::PopID();
        }
    }
    kit::endCard();

    const auto& looks = engine.looks();
    if (kit::beginCard({.id = "Looks", .title = "Looks", .state = {.text = looks.empty() ? "None" : std::to_string(looks.size())}})) {
        if (!looks.empty()) {
            std::vector<const char*> names;
            names.reserve(looks.size());
            for (const app::LookPreset& look : looks) {
                names.push_back(look.name.c_str());
            }
            selectedLook_ = std::clamp(selectedLook_, 0, static_cast<int>(names.size()) - 1);
            const app::LookPreset& now = looks[static_cast<std::size_t>(selectedLook_)];
            (void)pickRow("Look", &selectedLook_, names, now.description.empty() ? nullptr : now.description.c_str());
            const app::LookPreset& look = looks[static_cast<std::size_t>(selectedLook_)];
            if (kit::button("Use this look")) {
                const app::LookApplyResult result = engine.applyLookByName(look.name);
                lastLookResult_ = result.missing > 0 ? fmt::format("{} values set, {} not in this world", result.applied, result.missing)
                                                     : fmt::format("{} values set", result.applied);
            }
            if (!lastLookResult_.empty()) {
                ImGui::SameLine();
                ImGui::AlignTextToFramePadding();
                kit::fitText(lastLookResult_, palette().textMuted);
            }
        }
        (void)kit::fieldRow("New name");
        ImGui::InputText("##look-name", lookName_, sizeof(lookName_));
        if (kit::button("Keep this look", {.tooltip = "Keeps how it looks now"},
                        lookName_[0] != '\0' ? session::Gate::ok() : session::Gate{session::GateState::Disabled, "It needs a name.", {}})) {
            std::vector<app::LookPreset> updated = engine.looks();
            updated.push_back(app::captureLook(engine.params(), lookName_));
            engine.setLooks(std::move(updated));
            selectedLook_ = static_cast<int>(engine.looks().size()) - 1;
        }
    }
    kit::endCard();
}

namespace {

struct Mark {
    const char* name;
    bool* on;
    const char* tip = nullptr;
    bool live = true; // false: it belongs to something that is off
};

// Boxes to tick side by side, as many as fit.
void ticks(std::span<const Mark> marks) {
    const float wide = ImGui::GetContentRegionAvail().x;
    const int perRow = std::max(1, static_cast<int>(wide / 158.0f));
    const float left = ImGui::GetCursorPosX();
    int at = 0;
    for (const Mark& m : marks) {
        if (at % perRow != 0) {
            ImGui::SameLine();
            ImGui::SetCursorPosX(left + wide * static_cast<float>(at % perRow) / static_cast<float>(perRow));
        }
        ImGui::BeginDisabled(!m.live);
        kit::check(m.name, m.on);
        ImGui::EndDisabled();
        if (m.tip != nullptr && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_AllowWhenDisabled)) {
            tooltipUnformatted(m.tip);
        }
        ++at;
    }
}

[[nodiscard]] std::string onCount(std::span<const Mark> marks) {
    const auto n = std::ranges::count_if(marks, [](const Mark& m) { return *m.on; });
    return n == 0 ? std::string("None on") : fmt::format("{} on", n);
}

void tickCard(const char* title, std::span<const Mark> marks) {
    if (kit::beginCard({.id = title, .title = title, .state = {.text = onCount(marks)}})) {
        ticks(marks);
    }
    kit::endCard();
}

} // namespace

// What is drawn over the picture to see how the world is made. Everything here answers "why is it doing that" about the
// thing being looked at, which is why it is in World and not with the frame's time.
void WorldPanel::drawDebugOptions(app::Engine& engine, WorldEditor* editor) {
    (void)engine;
    const Mark shape[] = {
        {"Points", &debug.points},
        {"Bounds", &debug.bounds},
        {"Normals", &debug.normals},
        {"Density colour", &debug.density},
        {"Instance ids", &debug.instanceIds},
        {"Detail level", &debug.lod, "The detail each copy is drawn with: green is the whole mesh, then yellow, orange and red. Purple is not drawn, and grey is not "
                                     "known for this frame."},
        {"World axes", &debug.worldAxes},
        {"Camera's view", &debug.frustum, "The space the camera sees. It is the edge of the picture until the view is frozen."},
    };
    tickCard("Shapes", shape);

    const Mark things[] = {
        {"Bounds##entity", &debug.entityBounds},
        {"Origins", &debug.entityOrigins},
        {"Ids", &debug.entityIds, "Each character's bounds in the colour it is picked by"},
        {"Only what is drawn", &debug.submittedOnly, "Leaves out what the camera cannot see"},
        {"Trail", &debug.transformTrail, "Where the chosen character went in the last few seconds"},
        {"Skeletons", &debug.skeletons, "Every joint and bone"},
        {"Limb solving", &debug.motionChains, "Green: it reached. Amber: as far as the limb goes. Red: it could not be solved."},
        {"Limb targets", &debug.motionTargets, "What each limb was asked to reach, with a line to what was asked"},
        {"Foot contacts", &debug.motionContacts, "The ground under each foot and the gap between them"},
        {"Motion", &debug.motionVectors, "How fast the body goes, how that changes and which way it faces"},
        {"Body correction", &debug.motionCompensation, "Where the body was and where it was moved to. Red: a limb still cannot reach."},
    };
    if (kit::beginCard({.id = "Characters", .title = "Characters", .state = {.text = onCount(things)}})) {
        ticks(things);
        char chosen[128];
        std::snprintf(chosen, sizeof(chosen), "%s", debug.selectedEntity.c_str());
        (void)kit::fieldRow("Chosen one");
        if (ImGui::InputText("##chosen", chosen, sizeof(chosen))) {
            debug.selectedEntity = chosen;
        }
    }
    kit::endCard();

    drawNavigationOptions(editor);

    const Mark light[] = {
        {"Lights", &debug.lights, "Where every light is, its kind and how far it reaches"},
        {"Light clusters", &debug.lightClusters, "The cells lights are sorted into, and how many are in each"},
        {"Shadow casters", &debug.shadowCasters, "Green casts a shadow. Amber casts one though the camera cannot see it. Red casts none."},
        {"Shadow boxes", &debug.shadowCascades, "The space each shadow picture covers"},
        {"Shadow slices", &debug.shadowCascadeSlices, "The part of the view each shadow picture is for, in the same colour"},
    };
    if (kit::beginCard({.id = "Light and shadow", .title = "Light and shadow", .state = {.text = onCount(light)}})) {
        ticks(light);
        int shown = debug.shadowCascade;
        static const char* const kShadows[] = {"All", "1", "2", "3", "4", "5", "6", "7", "8"};
        int pick = shown + 1;
        if (pickRow("Shadow picture", &pick, kShadows)) {
            debug.shadowCascade = pick - 1;
        }
    }
    kit::endCard();

    const Mark air[] = {
        {"Wind", &debug.wind, "Which way the air moves and how hard, and where each thing that bends in it stands"},
        {"Vortex", &debug.vortex, "The funnel's mouth, throat, depth and the way it turns"},
        {"Fields", &debug.fields},
        {"Field arrows", &debug.fieldVectors},
        {"Paths", &debug.splines},
        {"Beams", &debug.beams, "Where particles start, the way they go and where they end"},
        {"Slice of shapes", &debug.sdfSlice, "A cut through the blended shapes"},
    };
    if (kit::beginCard({.id = "Air and fields", .title = "Air and fields", .state = {.text = onCount(air)}})) {
        ticks(air);
        kit::sliderRow("Slice height", &debug.sliceHeight, -20.0f, 20.0f, "%.1f m");
        float grid = static_cast<float>(debug.fieldGrid);
        if (kit::sliderRow("Arrows a side", &grid, 2.0f, 24.0f, "%.0f")) {
            debug.fieldGrid = static_cast<int>(std::lround(grid));
        }
    }
    kit::endCard();

    if (kit::beginCard({.id = "Drawing", .title = "How it is drawn", .startsOpen = false})) {
        kit::sliderRow("Point size", &debug.pointSize, 1.0f, 12.0f, "%.1f");
        kit::checkRow("Behind things", &debug.depthTest, "What is in front hides it");
    }
    kit::endCard();
}

// The navigation overlay's switches (ADR-197): "why is my character going that way", "why is it not going anywhere",
// "can it even get across the river". Every one of these can rightly draw nothing -- no characters, no ground to walk on,
// nothing selected, the camera pointing away -- so the editor says why, and it is printed.
void WorldPanel::drawNavigationOptions(WorldEditor* editor) {
    if (editor == nullptr) {
        return;
    }
    const Mark ways[] = {
        {"Route", &editor->showNavRoute, "The chosen character's way: its points, the leg it walks, where it goes and how it stands"},
        {"Ground", &editor->showNavGrid, "Where can be walked near the view: green can be stood on, and a brighter green is beside an edge"},
        {"Regions", &editor->navGridRegions, "Ground of one colour can be walked from end to end", editor->showNavGrid},
        {"Shores and views", &editor->showNavPoints, "Rings where the ground meets water, and stalks on high places"},
        {"Crowd", &debug.crowd, "Where each of a crowd is going"}, // ADR-2228
    };
    if (kit::beginCard({.id = "Finding the way", .title = "Finding the way", .state = {.text = onCount(ways)}})) {
        ticks(ways);
        ImGui::BeginDisabled(!editor->showNavGrid);
        kit::sliderRow("Ground around", &editor->navGridRadius, 10.0f, 400.0f, "%.0f m", "How far around the middle of the view the ground is drawn");
        ImGui::EndDisabled();
        kit::muted(editor->navStatus(), true);
    }
    kit::endCard();
}

void WorldPanel::drawGeneratorSection(app::Engine& engine, const scene::ProceduralGeometry& object) {
    if (!object.isGenerator()) {
        return;
    }
    const scene::GeneratorSpec& g = object.distribution.generator;
    if (!kit::beginCard({.id = "Generator", .title = "Generator", .state = {.text = g.name}})) {
        kit::endCard();
        return;
    }
    const scene::GeneratorWindow capacity = scene::generatorCapacity(g);
    kit::textRow("Seed", std::to_string(object.variation.seed));
    kit::textRow("Goes on", g.bounded ? "To its edges" : "Around the camera");
    kit::textRow("Cells", fmt::format("{} of {:.2f} m", capacity.cells(), g.cellSize));
    kit::textRow("Seen for", fmt::format("{:.0f} m", g.viewDistance));
    kit::textRow("Memory", fmt::format("{:.1f} MB", static_cast<double>(capacity.cells()) * 96.0 / (1024.0 * 1024.0)));
    const glm::mat4 genToWorld = object.distributionTransform.matrix();
    if (generatorPick && generatorPick->object == object.name &&
        kit::cardPart("picked", "The one picked", {.text = fmt::format("{}, {}", generatorPick->element.ix, generatorPick->element.iz)}, true)) {
        const scene::GeneratedElement& e = generatorPick->element;
        const glm::vec3 world = glm::vec3(genToWorld * glm::vec4(e.position, 1.0f));
        kit::textRow("Place", fmt::format("{:.2f}, {:.2f}, {:.2f}", world.x, world.y, world.z));
        kit::textRow("Size", fmt::format("{:.2f}", e.size));
        kit::textRow("Its chance", fmt::format("{:.3f}, {:.3f}, {:.3f}, {:.3f}", e.random.x, e.random.y, e.random.z, e.random.w));
        kit::textRow("Value", fmt::format("{:.2f}", e.value));
        kit::textRow("Glow", fmt::format("{:.2f}", e.emission));
        // The derived state: every effector's field as the GPU samples it for THIS element (its world
        // position and its own random), from the CPU reference -- the same numbers, no readback.
        const spatial::FieldSet& fields = engine.scene().fields;
        for (const spatial::Effector& eff : object.effectors) {
            const spatial::FieldSpec* f = fields.find(eff.field);
            if (f == nullptr) {
                continue;
            }
            const float s = spatial::sampleScalar(*f, world, engine.positionSeconds(), &fields, e.random.w);
            kit::textRow(f->name, fmt::format("{}: {:.3f}", spatial::effectorOpName(eff.op), s));
        }
    }
    // ADR-1118: bake a square of the world around the picked element (or the camera) into points.
    glm::vec2 centre(0.0f);
    if (generatorPick && generatorPick->object == object.name) {
        centre = glm::vec2(generatorPick->element.position.x, generatorPick->element.position.z);
    } else {
        const glm::vec3 cam = glm::vec3(glm::inverse(genToWorld) * glm::vec4(engine.scene().camera.position, 1.0f));
        centre = glm::vec2(cam.x, cam.z);
    }
    auto* composition = engine.composition();
    const scene::CompositionNode* node = nullptr;
    if (composition != nullptr) {
        for (std::size_t i = 0; i < engine.scene().procedurals.size(); ++i) {
            if (engine.scene().procedurals[i].name == object.name) {
                node = composition->nodeForProcedural(i);
                break;
            }
        }
    }
    (void)kit::fieldRow("Around it");
    kit::number("##bake", &bakeRadius, 1.0f, 500.0f, "%.1f m", 90.0f, 0.5f);
    kit::rowTip("How far to each side is turned into copies");
    ImGui::SameLine();
    if (kit::button("Turn into copies", {.tooltip = "Makes copies that can be moved one by one, and hides the generator"},
                    node != nullptr ? session::Gate::ok() : session::Gate{session::GateState::Disabled, "It is not an object of this scene.", {}})) {
        auto baked = composition->bakeGeneratorToPoints(node->name, centre, bakeRadius);
        bakeStatus_ = baked ? fmt::format("Made {}. The generator is hidden.", *baked) : baked.error().message;
    }
    if (!bakeStatus_.empty()) {
        kit::muted(bakeStatus_, true);
    }
    kit::endCard();
}

} // namespace avgen::ui
