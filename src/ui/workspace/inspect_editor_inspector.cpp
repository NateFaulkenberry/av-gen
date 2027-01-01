// The Edit inspector (ADR-2422; plan Phase E, E-3): sections for what is selected, every value a property row.
//
// What decides the rows is ui/edit/inspector_sections.*; this file draws them and wires the three things the kit does
// not own: where the rows come from (`parameter.search` for the owner, `material.list` for a node, the reader for the
// Environment's curated paths), the camera's reads (`camera.get`, `environment.get`) and a light's structural edits
// (add, remove, rename, duplicate through `document.patch`, one undo entry each).
//
// Every value edit is the kit's `propertyRow` over the frame's ONE `RowGesture`: press opens a values-scope transaction
// (ADR-2409), a drag sends the latest value once per frame, release is one history entry, Esc cancels. During a show
// the gate says what the engine's live tiers say (the live overlay is the one table); nothing here knows a tier.

#include "ui/workspace/inspect_editor.hpp"

#include "ui/workspace/edit_direction.hpp"

#include "scene/scene_types.hpp"
#include "ui/inspect/selection_logic.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/property_row.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/call_once.hpp"
#include "ui/session/gesture_transaction.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/ui_logic.hpp"
#include "ui/world_edit.hpp"
#include "ui/kit/menu.hpp"
#include "ui/kit/controls.hpp"

#include <fmt/format.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <set>
#include <span>

namespace avgen::ui::workspace {

namespace tool = avgen::ui::session::tool;
using nlohmann::json;

namespace {

void muted(std::string_view text, bool wrap = true) {
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    if (wrap) {
        ImGui::PushTextWrapPos(0.0f);
    }
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    if (wrap) {
        ImGui::PopTextWrapPos();
    }
    ImGui::PopStyleColor();
}

void warn(std::string_view text) {
    ImGui::PushStyleColor(ImGuiCol_Text, palette().warning);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

std::string vec3Text(const json& v) {
    if (!v.is_array() || v.size() < 3) {
        return "?";
    }
    return fmt::format("({:.1f}, {:.1f}, {:.1f})", v[0].get<double>(), v[1].get<double>(), v[2].get<double>());
}

} // namespace

// ---- who is inspected ----------------------------------------------------------------------------------------------

edit::Owner InspectEditor::inspectedOwner() const {
    const studio::ProjectWorkspaceState& project = store_->workspace.project;
    // An element (the environment, the camera) chosen after an object is what is looked at: the object stays selected, and
    // the subject goes back to it when the selection next changes (as worldSelectionOf has it).
    if (project.subject.kind == studio::InspectedSubject::Kind::Element) {
        if (project.subject.element == "environment") {
            return {edit::OwnerKind::Environment, {}};
        }
        if (project.subject.element == "camera") {
            return {edit::OwnerKind::Camera, {}};
        }
    }
    if (!project.selection.empty()) {
        const SelectionRef& primary = project.selection.primaryRef();
        switch (primary.kind) {
        case SelectionRef::Kind::Node: return {edit::OwnerKind::Node, primary.name};
        case SelectionRef::Kind::Light: return {edit::OwnerKind::Light, primary.name};
        case SelectionRef::Kind::Camera: return {edit::OwnerKind::Camera, primary.name};
        }
    }
    return {};
}

// ---- the inspector -------------------------------------------------------------------------------------------------

void InspectEditor::drawInspector(const std::function<void()>& about, const std::function<void()>& after) {
    if (!store_->session.projectOpen()) {
        kit::emptyState(kit::icon::kEdit, "No project", "Open a project to edit it.");
        return;
    }
    const edit::Owner subject = inspectedOwner();
    serviceLightOp();
    index_.update();
    drawSearchBox();
    if (const std::string* note = rowNote_.live(now_)) {
        warn(*note);
    }
    if (const std::string* notice = gesture_.notice(now_)) {
        warn(*notice);
    }

    // The search stays put; the rest scrolls under it, from the top when something else is looked at or looked for.
    kit::gap(kit::Gap::Group);
    const std::string looking = searching_ ? std::string("?") + searchBuf_ : fmt::format("{}/{}", static_cast<int>(subject.kind), subject.name);
    if (looking != lookingAt_) {
        lookingAt_ = looking;
        ImGui::SetNextWindowScroll(ImVec2(0.0f, 0.0f));
    }
    ImGui::PushStyleColor(ImGuiCol_ChildBg, 0);
    const bool body = ImGui::BeginChild("##inspector.body", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
    ImGui::PopStyleColor();
    if (body) {
        kit::PropertyRowEnv env;
        env.gesture = &gesture_;
        env.reader = &reader_;
        env.editGate = kit::rowEditGate(store_->availability);
        env.gates.edit = env.editGate;
        env.gates.addKey = store_->availability.gate(tool::sequencer_add_keyframe);
        env.gates.midiAvailable = host.midiAvailable ? host.midiAvailable() : false;
        env.now = now_;
        env.left = ImGui::GetCursorPosX();
        // The columns do not move when the scroll bar comes and goes.
        const bool scrollbar = ImGui::GetCurrentWindowRead()->ScrollbarY;
        env.width = std::max(1.0f, ImGui::GetContentRegionAvail().x - (scrollbar ? 0.0f : ImGui::GetStyle().ScrollbarSize));
        env.midiOf = [this](const std::string& path) {
            const auto it = midiTargets_.find(path);
            return it == midiTargets_.end() ? std::string{} : it->second;
        };
        if (env.width != heightsWidth_) {
            heightsWidth_ = env.width;
            heights_.clear();
        }
        readRoutes();
        readMidi();
        if (searching_) {
            drawAllValues(env, 0);
        } else {
            drawSubject(subject, about, after, env);
        }
    }
    ImGui::EndChild();
}

// What the selection holds, then every value there is.
void InspectEditor::drawSubject(const edit::Owner& subject, const std::function<void()>& about, const std::function<void()>& after,
                                kit::PropertyRowEnv& env) {
    if (subject.kind == edit::OwnerKind::None) {
        drawLightActions(subject);
        kit::gap(kit::Gap::Group);
        drawAllValues(env, 0);
        return;
    }
    drawInspectorHeader(subject);
    // Inspect's read-only facts (kind, parent, materials, Driven by, Where in frame), under the name, closed until asked.
    if (about && drawHeading("About", "section/about", 0, env, false)) {
        ImGui::Indent(kit::metrics().valueIndent);
        about();
        ImGui::Unindent(kit::metrics().valueIndent);
    }
    if (!focusPath_.empty()) {
        edit::InspectorSection opened;
        opened.title = "Opened from Problems";
        opened.groups.push_back({});
        opened.groups.back().rows.push_back({.path = focusPath_});
        drawSection(opened, "section/opened", env);
    }
    // The owner's effect stack comes first, closed when it is empty, so the long value lists below never push it off the
    // panel (and a jump from Problems or Create to `/effects` lands on it).
    drawEffectsSection(subject, env);
    switch (subject.kind) {
    case edit::OwnerKind::Node: drawNodeSections(subject.name, env); break;
    case edit::OwnerKind::Light: drawLightSections(subject.name, env); break;
    case edit::OwnerKind::Camera:
        if (isRigName(subject.name)) {
            drawRigView(subject.name);
        } else {
            drawCameraSection(env);
        }
        break;
    case edit::OwnerKind::Environment: drawEnvironmentSection(env); break;
    case edit::OwnerKind::None: break;
    }
    kit::gap(kit::Gap::Group);
    drawLightActions(subject);
    if (after) {
        after();
    }
    kit::gap(kit::Gap::Group);
    if (drawHeading("All values", "section/all", index_.tree().values().size(), env, false)) {
        drawAllValues(env, 1);
    }
}

// What MIDI moves, a few times a second: mappings change by hand.
void InspectEditor::readMidi() {
    if (host.midiTargets && now_ - midiReadAt_ >= std::chrono::milliseconds{250}) {
        midiReadAt_ = now_;
        midiTargets_ = host.midiTargets();
    }
}

// A curated row this scene does not register is not drawn.
void InspectEditor::dropUnregistered(edit::InspectorSection& section) const {
    if (!index_.ready()) {
        return;
    }
    for (edit::Group& g : section.groups) {
        std::erase_if(g.rows, [&](const edit::RowSpec& r) { return !index_.tree().has(r.path); });
        if (!g.gate.empty() && !index_.tree().has(g.gate)) {
            g.gate.clear();
        }
    }
    std::erase_if(section.groups, [](const edit::Group& g) { return g.rows.empty(); });
}

void InspectEditor::drawInspectorHeader(const edit::Owner& subject) {
    if (subject.kind == edit::OwnerKind::None) {
        return;
    }
    std::string name;
    std::string kind;
    const studio::ProjectWorkspaceState& project = store_->workspace.project;
    switch (subject.kind) {
    case edit::OwnerKind::Node: {
        name = subject.name;
        kind = "object";
        if (const auto& facts = inspect_->model().nodeFacts(); facts && facts->name == name && !facts->kind.empty()) {
            kind = facts->kind;
        }
        break;
    }
    case edit::OwnerKind::Light: {
        name = subject.name;
        kind = "light";
        for (const auto& l : inspect_->model().lights()) {
            if (l.name == subject.name && !l.type.empty()) {
                kind = l.type + " light";
            }
        }
        break;
    }
    case edit::OwnerKind::Camera:
        if (isRigName(subject.name)) {
            name = subject.name;
            kind = "camera";
        } else {
            name = "Main camera";
            kind = "the film's camera";
        }
        break;
    case edit::OwnerKind::Environment: name = "Environment"; kind = "sky, fog and wind"; break;
    case edit::OwnerKind::None: break;
    }
    if (!project.selection.empty() && project.selection.size() > 1) {
        kind += fmt::format(" (and {} more selected: edits apply to this one)", project.selection.size() - 1);
    }
    {
        kit::StrongScope strong;
        ImGui::TextUnformatted(name.c_str());
    }
    ImGui::SameLine();
    muted(kind, false);
    if (!project.selection.empty() && inspect_->host.frame) {
        const float side = kit::metrics().valueAction;
        kit::sameLineRight(side);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - (side - ImGui::GetTextLineHeight()) * 0.5f);
        if (kit::iconButton("Frame it", kit::icon::kFrame, "Frame it in the viewport (F)", session::Gate::ok(), palette().textMuted)) {
            inspect_->host.frame(false);
        }
    }
    kit::gap(kit::Gap::Group);
}

// ---- sections and rows ---------------------------------------------------------------------------------------------

void InspectEditor::drawRowSpec(const edit::RowSpec& spec, kit::PropertyRowEnv& env) {
    const kit::RowFacts* facts = reader_.facts(spec.path);
    if (facts == nullptr) {
        if (reader_.absent(spec.path)) {
            return; // this scene does not register it
        }
        drawnRows_.push_back(spec.path); // asked for, so the first answer arrives
        const ImVec2 at = ImGui::GetCursorPos();
        ImGui::SetCursorPosY(at.y + (kit::metrics().valueRowHeight - ImGui::GetFontSize()) * 0.5f);
        muted(spec.label.empty() ? kit::readableLabel({}, spec.path) : spec.label, false);
        const bool stacked = kit::rowColumns(env.width).stacked;
        ImGui::SetCursorPos(ImVec2(at.x, at.y + kit::metrics().valueRowPitch() * (stacked ? 2.0f : 1.0f)));
        return;
    }
    if (!facts->exposed) {
        return; // an internal value
    }
    drawnRows_.push_back(spec.path);
    kit::RowFacts shown = *facts;
    if (!spec.label.empty()) {
        shown.label = spec.label;
    }
    env.logarithmic = spec.logarithmic;
    env.note = spec.note;
    if (spec.ignored) {
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * 0.6f); // marked, not locked
    }
    const float x = ImGui::GetCursorPosX();
    const kit::PropertyRowResult result = kit::propertyRow(spec.path.c_str(), shown, env);
    env.logarithmic = false;
    env.note.clear();
    if (spec.ignored) {
        ImGui::PopStyleVar();
    }
    if (result.action) {
        applyRowAction(*result.action, spec.path);
    }
    if (spec.ignored && !spec.ignoredWhy.empty()) {
        ImGui::PushID(spec.path.c_str());
        muted(fmt::format("Not used now: {}.", spec.ignoredWhy), true);
        if (spec.fix) {
            ImGui::SetCursorPosX(x);
            if (kit::button(spec.fix->label.c_str())) {
                setOnce(spec.fix->path, spec.fix->value, spec.fix->label);
            }
        }
        ImGui::SetCursorPos(ImVec2(x, ImGui::GetCursorPosY() + kit::metrics().grid));
        ImGui::PopID();
    }
}

void InspectEditor::drawNodeSections(const std::string& node, kit::PropertyRowEnv& env) {
    edit::InspectorSection placement = edit::nodeSection(node);
    dropUnregistered(placement);
    drawSection(placement, "section/placement", env);

    std::set<std::string> skip;
    for (const std::string& p : placement.paths()) {
        skip.insert(p);
    }
    std::vector<std::string> materialPaths;
    if (const auto& m = inspect_->model().materials()) {
        for (const auto& row : m->rows) {
            materialPaths.push_back(row.path);
        }
    }
    const edit::InspectorSection material = edit::materialSection(node, materialPaths);
    if (material.rowCount() > 0) {
        drawSection(material, "section/material", env);
        for (const std::string& p : material.paths()) {
            skip.insert(p);
        }
    }
    if (!index_.ready()) {
        muted("Reading the values...");
        return;
    }
    // The rest, as the tree has it. What is open is said for objects in general ("wind"), so it is still open on the next
    // one selected. The layer filters it the way it filters the World panel's Inspector (one choice, the store's).
    edit::TreeLinesOptions o;
    o.root = "nodes/" + node;
    o.keyPrefix = "node/";
    o.depth = 1;
    o.skip = &skip;
    o.isOpen = [this](const std::string& key, bool byDefault) { return openNow(key, byDefault); };
    std::size_t hidden = 0;
    const std::string prefix = edit::nodePrefix(node);
    o.accept = [this, &hidden, &prefix, &skip](const std::string& path) {
        const bool shown = ui::layerShowsPath(store_->authoringLayer, path);
        if (!shown && path.starts_with(prefix) && !skip.contains(path)) {
            ++hidden;
        }
        return shown;
    };
    edit::TreeLines rest = edit::treeLines(index_.tree(), o);
    if (rest.values == 0 && hidden == 0) {
        return;
    }
    if (!drawHeading("Other values", "section/other", rest.values, env, rest.values <= 24)) {
        return;
    }
    const kit::RowColumns c = kit::rowColumns(env.width);
    const float indent = kit::metrics().valueIndent + ImGui::GetFontSize() + 6.0f;
    ImGui::SetCursorPosX(env.left + indent);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Layer");
    ImGui::SameLine(env.left + std::max(c.controlX, indent + 48.0f));
    ImGui::SetNextItemWidth(std::max(60.0f, env.left + c.controlEnd - ImGui::GetCursorPosX()));
    int current = static_cast<int>(store_->authoringLayer);
    const char* items[] = {ui::layerLabel(ui::AuthoringLayer::Beginner), ui::layerLabel(ui::AuthoringLayer::Intermediate),
                           ui::layerLabel(ui::AuthoringLayer::Advanced)};
    if (kit::combo("##layer", &current, items, 3)) {
        store_->authoringLayer = ui::layerFromIndex(current);
    }
    if (ImGui::IsItemHovered()) {
        ui::tooltip("How much is listed here and in the World panel.");
    }
    drawLines(rest.lines, env);
    if (hidden > 0) {
        ImGui::SetCursorPosX(env.left + indent);
        muted(fmt::format("{} more in Advanced", hidden), false);
    }
}

void InspectEditor::drawLightSections(const std::string& name, kit::PropertyRowEnv& env) {
    std::string type;
    for (const auto& l : inspect_->model().lights()) {
        if (l.name == name) {
            type = l.type;
        }
    }
    const std::string id = edit::lightIdOf(name);
    const std::vector<std::string> hits = index_.tree().under(edit::lightPrefix(id));
    if (!index_.ready()) {
        muted("Reading the values...");
    } else if (hits.empty()) {
        muted("This light was renamed in the scene file and its values are under its old name. Remove it and add it again.");
    } else {
        drawSection(edit::lightSection(id, type, hits), "section/light", env);
    }
    // Rename
    if (renameFor_ != name) {
        renameFor_ = name;
        std::snprintf(renameBuf_, sizeof(renameBuf_), "%s", name.c_str());
    }
}

void InspectEditor::drawCameraSection(kit::PropertyRowEnv& env) {
    extraPolls_.push_back("camera/mode");
    extraPolls_.push_back("camera/lens/useExplicitFov");
    const auto [mode, explicitFov] = cameraUse();
    // Where the film's camera is looking now (`camera.get`): read-only, revision-keyed.
    const session::ReadCache::Read cam = inspect_->model().cache().read(tool::camera_get, json::object(), session::Refetch::OnProject);
    if (cam.value != nullptr) {
        if (const auto it = cam.value->find("effective"); it != cam.value->end() && it->is_object()) {
            ImGui::Dummy(ImVec2(0.0f, kit::metrics().grid)); // off the heading above
            muted(fmt::format("Looking from {} toward {}, field of view {:.1f} degrees.", vec3Text(it->value("position", json())),
                              vec3Text(it->value("target", json())), it->value("fovDegrees", 0.0)),
                  true);
        }
    }
    // The film's direction and its shot spans, ahead of the camera's own values: the pointer table's `/autoDirector` and
    // `/cameraShotSpans` land here, and the long value list below must not push them out of view.
    ensureTabs();
    direction_->draw({.heading = [this, &env](const std::string& title, const std::string& key, std::size_t count, bool openByDefault) {
                          return drawHeading(title, key, count, env, openByDefault);
                      },
                      .left = env.left,
                      .labels = env.left + rowX(1),
                      .width = env.width},
                     now_);
    if (!index_.ready()) {
        muted("Reading the values...");
    } else {
        drawSection(edit::cameraSection(mode, explicitFov, index_.tree().under("camera/")), "section/camera", env);
    }
}

void InspectEditor::drawEnvironmentSection(kit::PropertyRowEnv& env) {
    const session::ReadCache::Read e = inspect_->model().cache().read(tool::environment_get, json::object(), session::Refetch::OnProject);
    if (e.value != nullptr) {
        std::string line;
        if (const auto it = e.value->find("environmentMap"); it != e.value->end() && it->is_string()) {
            line = "HDR environment: " + it->get<std::string>() + ". ";
        }
        if (const auto it = e.value->find("exposureCompensationEv"); it != e.value->end() && it->is_number()) {
            line += fmt::format("Exposure compensation {:+.1f} EV.", it->get<double>());
        }
        if (!line.empty()) {
            ImGui::Dummy(ImVec2(0.0f, kit::metrics().grid)); // off the heading above
            muted(line);
        }
    }
    if (!index_.ready()) {
        muted("Reading the values...");
        return;
    }
    drawSection(edit::environmentSection([this](const std::string& path) { return !index_.tree().has(path); }), "section/environment", env);
}

// ---- one value, once -----------------------------------------------------------------------------------------------

// A value set by a button (a marker's fix: switch the camera's mode): one gesture, one undo entry.
void InspectEditor::setOnce(const std::string& path, float value, const std::string& label) {
    const session::Gate gate = kit::rowEditGate(store_->availability);
    const kit::RowFacts* facts = reader_.facts(path);
    if (facts == nullptr || facts->base.empty()) {
        return;
    }
    if (gesture_.press(gate, label, path, facts->base, now_)) {
        gesture_.drag({value});
        if (gesture_.release(now_)) {
            reader_.noteBase(path, {value});
        }
    }
}

// ---- a camera of the collection (G-9) ------------------------------------------------------------------------------


// Whether `name` is a camera of the collection other than the film's own, from `camera.get`.
bool InspectEditor::isRigName(const std::string& name) {
    if (name.empty()) {
        return false;
    }
    const session::ReadCache::Read cam = inspect_->model().cache().read(tool::camera_get, json::object(), session::Refetch::OnProject);
    if (cam.value == nullptr) {
        return false;
    }
    const auto list = cam.value->find("cameras");
    if (list == cam.value->end() || !list->is_array()) {
        return false;
    }
    for (const json& c : *list) {
        if (c.value("name", std::string{}) == name) {
            return !c.value("main", false);
        }
    }
    return false;
}

void InspectEditor::drawRigView(const std::string& name) {
    const session::ReadCache::Read cam = inspect_->model().cache().read(tool::camera_get, json::object(), session::Refetch::OnProject);
    const json* rig = nullptr;
    if (cam.value != nullptr) {
        if (const auto list = cam.value->find("cameras"); list != cam.value->end() && list->is_array()) {
            for (const json& c : *list) {
                if (c.value("name", std::string{}) == name) {
                    rig = &c;
                }
            }
        }
    }
    if (rig == nullptr) {
        muted("Reading the cameras...");
        return;
    }
    const session::Gate gate = store_->availability.gate(tool::camera_set_rig);
    const std::string scenario = rig->value("eventScenario", std::string{});
    if (rig->value("live", false)) {
        const std::string reason = rig->value("reason", std::string{});
        muted(fmt::format("On screen now ({}{}{})", reason.empty() ? "director's cut" : reason, rig->contains("eventName") ? " " : "",
                          rig->value("eventName", std::string{})),
              true);
    }
    if (!scenario.empty()) {
        muted(fmt::format("Watches the '{}' scenario.", scenario));
    }
    std::string why;
    // The lens: one drag, one undo entry, written when the drag ends.
    float mm = rig->value("lensMm", 0.0f);
    if (rigLensFor_ != name || !ImGui::IsMouseDown(0)) {
        rigLens_ = mm;
        rigLensFor_ = name;
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Lens");
    ImGui::SameLine(110.0f);
    ImGui::BeginDisabled(!gate.enabled());
    ImGui::SetNextItemWidth(160.0f);
    ImGui::DragFloat("##rig.lens", &rigLens_, 0.5f, 0.0f, 200.0f, rigLens_ > 0.0f ? "%.0f mm" : "use the field of view");
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        if (!session::callOnce(*client_, "Change lens of " + name, tool::camera_set_rig, json{{"name", name}, {"lensMm", rigLens_}}, why)) {
            rigNote_ = "The lens was not changed: " + why;
        }
    }
    bool offered = rig->value("autoDirector", false);
    if (kit::check("Available to the Auto-director", &offered)) {
        if (!session::callOnce(*client_, (offered ? "Offer " : "Withhold ") + name + (offered ? " to the Auto-director" : " from the Auto-director"),
                      tool::camera_set_rig, json{{"name", name}, {"autoDirector", offered}}, why)) {
            rigNote_ = "That was not changed: " + why;
        }
    }
    ImGui::EndDisabled();
    if (!gate.enabled() && !gate.reason.empty()) {
        muted(gate.reason + (gate.retry.empty() ? std::string{} : " (" + gate.retry + ")"), true);
    }
    muted(fmt::format("At {} looking toward {}.", vec3Text(rig->value("position", json())), vec3Text(rig->value("target", json()))));

    // Look through: Studio's own viewpoint, never a Session call.
    const std::vector<scene::CameraRig> rigs = inspect_->host.rigs ? inspect_->host.rigs() : std::vector<scene::CameraRig>{};
    const scene::CameraRig* handle = nullptr;
    for (const scene::CameraRig& r : rigs) {
        if (r.name == name) {
            handle = &r;
        }
    }
    const scene::ViewportView view = inspect_->host.view ? inspect_->host.view() : scene::ViewportView{};
    const bool through = handle != nullptr && view.mode == scene::ViewportCamera::Through && view.camera == handle->id;
    const session::Gate can = handle == nullptr || !inspect_->host.setView ? session::Gate{session::GateState::Disabled, "The viewport cannot look through it", {}}
                                                                           : session::Gate::ok();
    if (kit::button(through ? "Stop looking through" : "Look through", {.on = through}, can)) {
        inspect_->host.setView(through ? scene::ViewportView{} : scene::ViewportView{scene::ViewportCamera::Through, handle->id});
    }
    ImGui::SameLine();
    const auto pose = inspect_->host.viewpoint ? inspect_->host.viewpoint() : std::nullopt;
    const session::Gate place = pose ? gate : session::Gate{session::GateState::Disabled, "The viewport has no viewpoint now", {}};
    if (kit::button("Place at the viewpoint", {}, place) && pose) {
        const auto& p = pose->first;
        const auto& t = pose->second;
        if (!session::callOnce(*client_, "Place " + name, tool::camera_set_rig,
                      json{{"name", name}, {"position", {p[0], p[1], p[2]}}, {"target", {t[0], t[1], t[2]}}}, why)) {
            rigNote_ = "The camera was not moved: " + why;
        }
    }
    kit::flow(kit::buttonSize("Delete").x);
    if (kit::button("Delete", {}, store_->availability.gate(tool::camera_remove))) {
        if (session::callOnce(*client_, "Delete " + name, tool::camera_remove, json{{"name", name}}, why)) {
            selectWorld(*store_, WorldSelection{WorldSelection::Kind::Camera, ""});
            rigNote_.clear();
        } else {
            rigNote_ = "The camera was not deleted: " + why;
        }
    }
    if (!rigNote_.empty()) {
        warn(rigNote_);
    }
}

// ---- a light's structural edits ------------------------------------------------------------------------------------

namespace {

session::Gate lightEditGate(const session::AvailabilityCache& a) {
    const session::ToolId tools[] = {tool::transaction_begin, tool::document_patch};
    return a.gate(std::span<const session::ToolId>(tools));
}

// One `document.patch` as one undo entry named `label`. False with `why` when it was refused.
// `findings` is the refusal's `details.findings` (what the patch would have broken), for the Problems tab.
bool patchScene(session::SessionClient& client, const std::string& label, const json& ops, std::string& why, json& findings) {
    const auto keep = [&findings](const std::optional<ai::ToolError>& e) {
        if (e && e->details.is_object()) {
            if (const auto it = e->details.find("findings"); it != e->details.end() && it->is_array()) {
                findings = *it;
            }
        }
    };
    session::GestureTransaction g(client, label);
    if (!g.begin()) {
        why = g.error() ? g.error()->message : std::string("refused");
        return false;
    }
    g.set(tool::document_patch, json{{"document", "scene"}, {"patch", ops}}, "scene");
    const api::CallResult done = g.commit();
    if (!done.success) {
        why = done.error ? done.error->message : std::string("refused");
        keep(done.error);
        return false;
    }
    if (g.error()) { // a refused patch leaves the gesture open with the error; commit then holds no change
        why = g.error()->message;
        keep(g.error());
        return false;
    }
    return true;
}

} // namespace

// A refused patch's findings go to the Problems tab, and the note says so.
void InspectEditor::notePatchRefused(const json& findings) {
    if (findings.is_array() && !findings.empty() && problems_.setPatch(findings)) {
        lightNote_ += " The reasons are in Problems.";
    }
}

void InspectEditor::drawLightActions(const edit::Owner& subject) {
    const session::Gate gate = lightEditGate(store_->availability);
    // Add: a new light of a kind, in front of the editor camera, selected.
    if (kit::button("Add Light...", {}, gate)) {
        ImGui::OpenPopup("##addlight");
    }
    if (const kit::MenuLook look; ImGui::BeginPopup("##addlight")) {
        static const struct {
            const char* label;
            const char* type;
        } kinds[] = {{"Point", "point"}, {"Spot", "spot"}, {"Directional", "directional"}, {"Area", "rect"}};
        for (const auto& k : kinds) {
            if (ImGui::MenuItem(k.label)) {
                std::vector<std::string> taken;
                for (const auto& l : inspect_->model().lights()) {
                    taken.push_back(l.name);
                }
                std::string name = std::string(k.label) + " Light";
                for (int n = 2; std::find(taken.begin(), taken.end(), name) != taken.end(); ++n) {
                    name = fmt::format("{} Light {}", k.label, n);
                }
                // In front of the viewpoint, aimed where it looks. The film's camera when nothing else is known.
                float position[3] = {0.0f, 3.0f, 0.0f};
                float direction[3] = {0.0f, -0.7f, -0.7f};
                const session::ReadCache::Read cam =
                    inspect_->model().cache().read(tool::camera_get, json::object(), session::Refetch::OnProject);
                if (cam.value != nullptr) {
                    if (const auto it = cam.value->find("effective"); it != cam.value->end() && it->is_object()) {
                        const json from = it->value("position", json());
                        const json to = it->value("target", json());
                        if (from.is_array() && to.is_array() && from.size() >= 3 && to.size() >= 3) {
                            float f[3];
                            float len = 0.0f;
                            for (int i = 0; i < 3; ++i) {
                                f[i] = to[i].get<float>() - from[i].get<float>();
                                len += f[i] * f[i];
                            }
                            len = std::sqrt(len);
                            if (len > 1e-4f) {
                                const float stand = std::clamp(len * 0.45f, 1.5f, 40.0f);
                                for (int i = 0; i < 3; ++i) {
                                    direction[i] = f[i] / len;
                                    position[i] = from[i].get<float>() + direction[i] * stand;
                                }
                                if (std::string_view(k.type) == "directional") {
                                    position[1] += stand * 0.8f;
                                }
                            }
                        }
                    }
                }
                // The scene's document says whether it has a `lights` list to append to (a scene with no lights has none).
                if (lightOp_.kind == 0) {
                    lightOp_.kind = 4;
                    lightOp_.name = name;
                    lightOp_.type = k.type;
                    std::copy(position, position + 3, lightOp_.position);
                    std::copy(direction, direction + 3, lightOp_.direction);
                    lightOp_.get = client_->call(tool::document_get, json{{"document", "scene"}});
                }
            }
        }
        ImGui::EndPopup();
    }
    if (subject.kind == edit::OwnerKind::Light) {
        ImGui::SameLine();
        if (kit::button("Duplicate", {}, gate)) {
            startLightOp(3, subject.name, subject.name + " Copy");
        }
        ImGui::SameLine();
        if (kit::button("Remove", {}, gate)) {
            startLightOp(1, subject.name, {});
        }
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::PushID("rename");
        if (ImGui::InputTextWithHint("##name", "Rename (Enter)", renameBuf_, sizeof(renameBuf_), ImGuiInputTextFlags_EnterReturnsTrue) &&
            renameBuf_[0] != 0 && subject.name != renameBuf_ && gate.enabled()) {
            startLightOp(2, subject.name, renameBuf_);
        }
        ImGui::PopID();
    }
    if (!gate.enabled()) {
        muted(gate.reason + (gate.retry.empty() ? std::string{} : " (" + gate.retry + ")"), true);
    }
    if (!lightNote_.empty()) {
        muted(lightNote_);
    }
}

// Remove, rename and duplicate need the light's place in the scene document: `document.get` first, then the patch.
void InspectEditor::startLightOp(int kind, const std::string& name, const std::string& arg) {
    if (lightOp_.kind != 0) {
        return;
    }
    lightOp_.kind = kind;
    lightOp_.name = name;
    lightOp_.arg = arg;
    lightOp_.get = client_->call(tool::document_get, json{{"document", "scene"}});
}

void InspectEditor::serviceLightOp() {
    if (lightOp_.kind == 0 || !lightOp_.get.valid() || !lightOp_.get.done()) {
        return;
    }
    const LightOp op = lightOp_;
    lightOp_ = {};
    const api::CallResult& r = op.get.result();
    if (!r.success) {
        lightNote_ = "The scene could not be read: " + (r.error ? r.error->message : std::string("refused"));
        return;
    }
    const json* lights = nullptr;
    if (const auto c = r.result.find("content"); c != r.result.end() && c->is_object()) {
        if (const auto l = c->find("lights"); l != c->end()) {
            lights = &*l;
        }
    }
    if (op.kind == 4) {
        const bool first = lights == nullptr || !lights->is_array();
        std::string why;
        json findings;
        if (patchScene(*client_, "Add " + op.name, edit::addLightPatch(op.type, op.name, op.position, op.direction, first), why,
                       findings)) {
            lightNote_ = fmt::format("Added {}.", op.name);
            store_->select({SelectionRef{SelectionRef::Kind::Light, op.name}});
        } else {
            lightNote_ = "The light was not added: " + why;
            notePatchRefused(findings);
        }
        return;
    }
    if (lights == nullptr) {
        lightNote_ = "This scene's document has no lights.";
        return;
    }
    json ops;
    std::string label;
    std::string select;
    if (op.kind == 1) {
        ops = edit::removeLightPatch(*lights, op.name);
        label = "Remove " + op.name;
    } else {
        ops = json::array();
        for (std::size_t i = 0; i < lights->size(); ++i) {
            const json& l = (*lights)[i];
            if (!l.is_object() || l.value("name", std::string{}) != op.name) {
                continue;
            }
            const std::string at = "/lights/" + std::to_string(i);
            if (op.kind == 2) {
                // The parameters keep their id through a rename: pin it to the id the light has now.
                const std::string id = l.value("id", edit::lightIdOf(op.name));
                ops.push_back(json{{"op", "test"}, {"path", at + "/name"}, {"value", op.name}});
                ops.push_back(json{{"op", "add"}, {"path", at + "/id"}, {"value", id}});
                ops.push_back(json{{"op", "replace"}, {"path", at + "/name"}, {"value", op.arg}});
                label = "Rename " + op.name;
                select = op.arg;
            } else {
                json copy = l;
                copy["name"] = op.arg;
                copy.erase("id"); // a copy gets its own id
                ops.push_back(json{{"op", "add"}, {"path", "/lights/-"}, {"value", std::move(copy)}});
                label = "Duplicate " + op.name;
                select = op.arg;
            }
        }
    }
    if (!ops.is_array() || ops.empty()) {
        lightNote_ = fmt::format("'{}' is not in the scene document.", op.name);
        return;
    }
    std::string why;
    json findings;
    if (patchScene(*client_, label, ops, why, findings)) {
        lightNote_ = label + ".";
        if (!select.empty()) {
            store_->select({SelectionRef{SelectionRef::Kind::Light, select}});
        } else {
            store_->clearSelection();
        }
    } else {
        lightNote_ = label + " was refused: " + why;
        notePatchRefused(findings);
    }
}

} // namespace avgen::ui::workspace
