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

#include <fmt/format.h>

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

constexpr std::size_t kMaxRows = 120;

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
    if (!project.selection.empty()) {
        const SelectionRef& primary = project.selection.primaryRef();
        switch (primary.kind) {
        case SelectionRef::Kind::Node: return {edit::OwnerKind::Node, primary.name};
        case SelectionRef::Kind::Light: return {edit::OwnerKind::Light, primary.name};
        case SelectionRef::Kind::Camera: return {edit::OwnerKind::Camera, primary.name};
        }
    }
    if (project.subject.kind == studio::InspectedSubject::Kind::Element) {
        if (project.subject.element == "environment") {
            return {edit::OwnerKind::Environment, {}};
        }
        if (project.subject.element == "camera") {
            return {edit::OwnerKind::Camera, {}};
        }
    }
    return {};
}

// ---- the inspector -------------------------------------------------------------------------------------------------

void InspectEditor::drawInspector(const std::function<void()>& about) {
    if (!store_->session.projectOpen()) {
        kit::emptyState(kit::icon::kEdit, "No project", "Open a project to edit it.");
        return;
    }
    const edit::Owner subject = inspectedOwner();
    serviceLightOp();
    drawSearchBox();

    kit::PropertyRowEnv env;
    env.gesture = &gesture_;
    env.reader = &reader_;
    env.editGate = kit::rowEditGate(store_->availability);
    env.gates.edit = env.editGate;
    env.gates.addKey = store_->availability.gate(tool::sequencer_add_keyframe);
    env.gates.midiAvailable = host.midiAvailable ? host.midiAvailable() : false;
    env.now = now_;
    readRoutes();

    if (const std::string* notice = gesture_.notice(now_)) {
        warn(*notice);
    }
    const bool searching = searchBuf_[0] != 0 || !browseGroup_.empty();
    if (searching) {
        drawSearchResults(env);
        return;
    }
    // What the selection's own feed asks for.
    std::string query;
    std::string group;
    switch (subject.kind) {
    case edit::OwnerKind::Node: query = edit::nodePrefix(subject.name); break;
    case edit::OwnerKind::Light: query = edit::lightPrefix(edit::lightIdOf(subject.name)); break;
    case edit::OwnerKind::Camera: group = isRigName(subject.name) ? std::string{} : std::string("camera"); break;
    default: break;
    }
    const std::string key = query + "|" + group;
    if (key != searchedFor_) {
        searchedFor_ = key;
        search_.setQuery(query, now_);
        search_.setGroup(group, now_);
    }
    search_.update(now_);

    drawInspectorHeader(subject);
    // Inspect's read-only facts (kind, parent, materials, Driven by, Where in frame), under the name, closed until asked.
    if (about && subject.kind != edit::OwnerKind::None && ImGui::CollapsingHeader("About")) {
        about();
    }
    if (!focusPath_.empty()) {
        edit::InspectorSection opened;
        opened.title = "Opened from Problems";
        opened.groups.push_back({});
        opened.groups.back().rows.push_back({.path = focusPath_});
        drawSection(opened, env);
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
    case edit::OwnerKind::None:
        muted("Nothing selected. Pick something in the outline or click it in the picture and its values show here; the "
              "environment and the camera are in the outline too.");
        drawGroupBrowser();
        break;
    }
    if (!rowNote_.empty()) {
        muted(rowNote_);
    }
    drawLightActions(subject);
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
            name = "Camera";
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
    ImGui::Separator();
}

void InspectEditor::drawSearchBox() {
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##inspector.search", "Search every parameter...", searchBuf_, sizeof(searchBuf_));
    if (ImGui::IsItemHovered()) {
        tooltipUnformatted("Finds any value in the project by name or path. Esc clears it.");
    }
    if (ImGui::IsItemFocused() && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        searchBuf_[0] = 0;
    }
    typed_.setQuery(searchBuf_, now_);
    typed_.setGroup(browseGroup_, now_);
    typed_.update(now_);
}

// Nothing selected: the parameter groups of the project, so every value the legacy Parameters list showed is one click
// away (the music meter, post-processing, signals: values that belong to no node, light or camera).
void InspectEditor::drawGroupBrowser() {
    const session::ReadCache::Read groups =
        inspect_->model().cache().read(tool::parameter_list_groups, json::object(), session::Refetch::OnScene);
    if (groups.value == nullptr) {
        return;
    }
    const auto it = groups.value->find("groups");
    if (it == groups.value->end() || !it->is_array()) {
        return;
    }
    muted("Browse by group", false);
    for (const json& g : *it) {
        if (!g.is_object() || !g.contains("group") || !g.at("group").is_string()) {
            continue;
        }
        const std::string name = g.at("group").get<std::string>();
        const std::string label = fmt::format("{}  ({})###grp.{}", name.empty() ? "(ungrouped)" : name, g.value("parameters", 0), name);
        if (ImGui::Selectable(label.c_str()) && !name.empty()) {
            browseGroup_ = name;
        }
    }
}

void InspectEditor::drawSearchResults(kit::PropertyRowEnv& env) {
    if (!browseGroup_.empty()) {
        if (ImGui::SmallButton("Back")) {
            browseGroup_.clear();
            return;
        }
        ImGui::SameLine();
        muted("Group: " + browseGroup_, false);
        if (browseGroup_ == "harmony" && host.harmonyWheel) {
            host.harmonyWheel([this](const std::string& path, float value) { setOnce(path, value, "Colour wheel"); });
            ImGui::Spacing();
        }
    }
    if (typed_.pending() && typed_.hits().empty()) {
        muted("Looking for values...");
        return;
    }
    if (typed_.hits().empty()) {
        muted("Nothing matches. Try a part of the name: 'fog', 'emissive', 'camera/fov'.");
        return;
    }
    muted(fmt::format("{} match{}", typed_.matched(), typed_.matched() == 1 ? "" : "es"), false);
    std::size_t shown = 0;
    for (const edit::ParamHit& hit : typed_.hits()) {
        if (++shown > kMaxRows) {
            break;
        }
        // Whose value it is, and a way to open the owner. The row itself works in place.
        const edit::Owner owner = edit::ownerOf(hit.path);
        std::string ownerText = owner.name.empty() ? hit.path.substr(0, hit.path.find('/')) : owner.name;
        ImGui::PushID(hit.path.c_str());
        muted(ownerText, false);
        if (owner.kind == edit::OwnerKind::Node || owner.kind == edit::OwnerKind::Light) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Select")) {
                const auto kind = owner.kind == edit::OwnerKind::Node ? SelectionRef::Kind::Node : SelectionRef::Kind::Light;
                std::string name = owner.name;
                if (kind == SelectionRef::Kind::Light) {
                    for (const auto& l : inspect_->model().lights()) { // the id is the sanitised name
                        if (edit::lightIdOf(l.name) == owner.name) {
                            name = l.name;
                        }
                    }
                }
                store_->select({SelectionRef{kind, name}});
                searchBuf_[0] = 0;
            }
        }
        if (owner.kind == edit::OwnerKind::Environment || owner.kind == edit::OwnerKind::Camera) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Open")) {
                selectWorld(*store_, WorldSelection{owner.kind == edit::OwnerKind::Camera ? WorldSelection::Kind::Camera
                                                                                          : WorldSelection::Kind::Environment,
                                                    ""});
                searchBuf_[0] = 0;
            }
        }
        ImGui::PopID();
        edit::RowSpec spec;
        spec.path = hit.path;
        // A camera value the camera's mode or lens does not use says so here too, with the fix, as it does in the
        // Camera section.
        if (hit.path.rfind("camera/", 0) == 0) {
            extraPolls_.push_back("camera/mode");
            extraPolls_.push_back("camera/lens/useExplicitFov");
            const kit::RowFacts* mode = reader_.facts("camera/mode");
            const kit::RowFacts* fov = reader_.facts("camera/lens/useExplicitFov");
            const int modeValue = mode != nullptr && !mode->base.empty() ? static_cast<int>(std::lround(mode->base[0])) : 1;
            const bool explicitFov = fov == nullptr || fov->base.empty() || fov->base[0] >= 0.5f;
            const ParameterInertness inert = parameterInertness(hit.path, modeValue, explicitFov);
            if (inert.inert) {
                spec.ignored = true;
                spec.ignoredWhy = std::string(inert.because) + ", and this belongs to " + std::string(inert.belongsTo);
                spec.fix = edit::RowFix{std::string(inert.fixPath), inert.fixValue, std::string(inert.fixLabel)};
            }
        }
        drawRowSpec(spec, env);
    }
    if (typed_.more() && ImGui::SmallButton("Show more")) {
        typed_.loadMore();
    }
    if (typed_.matched() > kMaxRows) {
        muted(fmt::format("Showing the first {} of {}. Narrow the search to see the rest.", kMaxRows,
                          typed_.matched()));
    }
    // Every value is reachable here: the group list of an empty inspector names each group and how many it holds.
    if (ImGui::SmallButton("Browse every value by group")) {
        searchBuf_[0] = 0;
        browseGroup_.clear();
        store_->clearSelection();
        store_->inspect(studio::InspectedSubject{});
    }
}

// ---- sections and rows ---------------------------------------------------------------------------------------------

void InspectEditor::drawRowSpec(const edit::RowSpec& spec, kit::PropertyRowEnv& env) {
    const kit::RowFacts* facts = reader_.facts(spec.path);
    if (facts == nullptr) {
        if (reader_.absent(spec.path)) {
            return; // this scene does not register it
        }
        drawnRows_.push_back(spec.path); // asked for, so the first answer arrives
        muted(spec.label.empty() ? kit::readableLabel({}, spec.path) : spec.label, false);
        return;
    }
    if (!facts->exposed) {
        return; // an internal value: the legacy Parameters list never showed it either
    }
    drawnRows_.push_back(spec.path);
    kit::RowFacts shown = *facts;
    if (!spec.label.empty()) {
        shown.label = spec.label;
    }
    env.logarithmic = spec.logarithmic;
    if (spec.ignored) {
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * 0.6f); // marked, not locked
    }
    const kit::PropertyRowResult result = kit::propertyRow(spec.path.c_str(), shown, env);
    env.logarithmic = false;
    if (spec.ignored) {
        ImGui::PopStyleVar();
    }
    if (result.action) {
        applyRowAction(*result.action, spec.path);
    }
    if (spec.ignored && !spec.ignoredWhy.empty()) {
        ImGui::PushID(spec.path.c_str());
        muted(fmt::format("Ignored: {}. The value is kept and saved.", spec.ignoredWhy), true);
        if (spec.fix) {
            if (ImGui::SmallButton(spec.fix->label.c_str())) {
                setOnce(spec.fix->path, spec.fix->value, spec.fix->label);
            }
        }
        ImGui::PopID();
    }
    if (!spec.note.empty()) {
        muted(spec.note);
    }
}

void InspectEditor::drawSection(const edit::InspectorSection& section, kit::PropertyRowEnv& env, bool defaultOpen) {
    ImGui::PushID(section.title.c_str());
    const bool open = ImGui::CollapsingHeader(section.title.c_str(), defaultOpen ? ImGuiTreeNodeFlags_DefaultOpen : 0);
    if (open) {
        if (!section.hint.empty()) {
            muted(section.hint);
        }
        if (section.rowCount() == 0) {
            muted(section.empty.empty() ? "Nothing to set." : section.empty);
        }
        // One label column for the whole section, as wide as its longest label (the row caps it).
        float widest = 0.0f;
        for (const edit::Group& g : section.groups) {
            for (const edit::RowSpec& r : g.rows) {
                const kit::RowFacts* f = reader_.facts(r.path);
                if (f != nullptr && f->exposed) {
                    const std::string label = r.label.empty() ? kit::readableLabel(f->label, f->path) : r.label;
                    widest = std::max(widest, ImGui::CalcTextSize(label.c_str()).x);
                }
            }
        }
        const float savedLabelWidth = env.labelWidth;
        env.labelWidth = widest > 0.0f ? widest + 2.0f * kit::metrics().itemSpacingX + ImGui::GetStyle().IndentSpacing : 0.0f;
        for (const edit::Group& g : section.groups) {
            ImGui::PushID(g.title.c_str());
            bool groupOpen = true;
            if (!g.title.empty()) {
                groupOpen = ImGui::TreeNodeEx(g.title.c_str(), ImGuiTreeNodeFlags_SpanAvailWidth |
                                                                  (g.open ? ImGuiTreeNodeFlags_DefaultOpen : 0));
            }
            if (groupOpen) {
                bool on = true;
                for (const edit::RowSpec& r : g.rows) {
                    if (r.path == g.gate) {
                        const kit::RowFacts* gate = reader_.facts(g.gate);
                        on = gate == nullptr || gate->base.empty() || gate->base[0] >= 0.5f;
                        drawRowSpec(r, env);
                        ImGui::BeginDisabled(!on);
                    } else {
                        drawRowSpec(r, env);
                    }
                }
                if (!g.gate.empty() && !g.rows.empty()) {
                    ImGui::EndDisabled();
                }
                if (!g.title.empty()) {
                    ImGui::TreePop();
                }
            }
            ImGui::PopID();
        }
        env.labelWidth = savedLabelWidth;
    }
    ImGui::PopID();
}

void InspectEditor::drawNodeSections(const std::string& node, kit::PropertyRowEnv& env) {
    const edit::InspectorSection placement = edit::nodeSection(node);
    // Absent rows are dropped by the row itself; the section only asks.
    drawSection(placement, env);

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
        drawSection(material, env);
        for (const std::string& p : material.paths()) {
            skip.insert(p);
        }
    }
    std::vector<std::string> hits;
    for (const edit::ParamHit& h : search_.hits()) {
        hits.push_back(h.path);
    }
    // The layer filters this list the way the World panel's Inspector does (one choice, the store's).
    {
        int current = static_cast<int>(store_->authoringLayer);
        const char* items[] = {ui::layerLabel(ui::AuthoringLayer::Beginner), ui::layerLabel(ui::AuthoringLayer::Intermediate),
                               ui::layerLabel(ui::AuthoringLayer::Advanced)};
        ImGui::SetNextItemWidth(160.0f);
        if (ImGui::Combo("Layer", &current, items, 3)) {
            store_->authoringLayer = ui::layerFromIndex(current);
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Beginner: world macros, atmosphere, camera.\nIntermediate: also generators, fields, materials, deformers.\nAdvanced: every parameter.\nThe World panel's Layer is the same choice.");
        }
    }
    const std::size_t allHits = hits.size();
    hits = ui::pathsShownBy(store_->authoringLayer, hits);
    const edit::InspectorSection params = edit::parametersSection(node, hits, skip);
    if (search_.pending() && allHits == 0) {
        muted("Looking for values...");
    } else {
        drawSection(params, env, params.rowCount() <= 24);
    }
    if (hits.size() < allHits) {
        muted(std::to_string(allHits - hits.size()) + " more values are hidden by the Layer. Choose Advanced to see every value.");
    }
    if (search_.more() && ImGui::SmallButton("Show more")) {
        search_.loadMore();
    }
    // The node's own light, and its wind, are in the groups above when it has them: they are parameters like the rest.
}

void InspectEditor::drawLightSections(const std::string& name, kit::PropertyRowEnv& env) {
    std::string type;
    bool known = false;
    for (const auto& l : inspect_->model().lights()) {
        if (l.name == name) {
            type = l.type;
            known = true;
        }
    }
    (void)known;
    const std::string id = edit::lightIdOf(name);
    std::vector<std::string> hits;
    for (const edit::ParamHit& h : search_.hits()) {
        hits.push_back(h.path);
    }
    if (hits.empty()) {
        if (search_.pending()) {
            muted("Looking for values...");
        } else {
            muted(fmt::format("No values are registered under lights/{}/. A light renamed in the scene file keeps its "
                              "old id; remove it and add it again, or edit it in Advanced.",
                              id));
        }
    } else {
        drawSection(edit::lightSection(id, type, hits), env);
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
    const kit::RowFacts* mode = reader_.facts("camera/mode");
    const kit::RowFacts* fov = reader_.facts("camera/lens/useExplicitFov");
    const int modeValue = mode != nullptr && !mode->base.empty() ? static_cast<int>(std::lround(mode->base[0])) : 1;
    const bool explicitFov = fov == nullptr || fov->base.empty() || fov->base[0] >= 0.5f;
    std::vector<std::string> hits;
    for (const edit::ParamHit& h : search_.hits()) {
        hits.push_back(h.path);
    }
    // Where the film's camera is looking now (`camera.get`): read-only, revision-keyed.
    const session::ReadCache::Read cam = inspect_->model().cache().read(tool::camera_get, json::object(), session::Refetch::OnProject);
    if (cam.value != nullptr) {
        if (const auto it = cam.value->find("effective"); it != cam.value->end() && it->is_object()) {
            muted(fmt::format("Looking from {} toward {}, field of view {:.1f} degrees.", vec3Text(it->value("position", json())),
                              vec3Text(it->value("target", json())), it->value("fovDegrees", 0.0)),
                  true);
        }
    }
    // The film's direction and its shot spans, ahead of the camera's own values: the pointer table's `/autoDirector` and
    // `/cameraShotSpans` land here, and the long value list below must not push them out of view.
    ensureTabs();
    direction_->draw(now_);
    if (hits.empty() && search_.pending()) {
        muted("Looking for values...");
    } else {
        drawSection(edit::cameraSection(modeValue, explicitFov, hits), env);
    }
    muted("The camera looks where it travels, so there is no \"aim at selection\" here. Move it with the values above, "
          "the shots, or the path.");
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
            muted(line);
        }
    }
    const edit::InspectorSection section = edit::environmentSection([this](const std::string& path) { return reader_.absent(path); });
    drawSection(section, env);
    bool windMissing = true;
    for (const edit::Group& g : section.groups) {
        windMissing = windMissing && g.title != "Wind";
    }
    if (windMissing) {
        muted("This scene has no wind field.");
    }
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
        muted(fmt::format("LIVE now ({}{}{})", reason.empty() ? "director's cut" : reason, rig->contains("eventName") ? " " : "",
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
    if (ImGui::Checkbox("Available to the Auto-director", &offered)) {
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
    ImGui::BeginDisabled(handle == nullptr || !inspect_->host.setView);
    if (ImGui::Button(through ? "Stop looking through" : "Look through")) {
        inspect_->host.setView(through ? scene::ViewportView{} : scene::ViewportView{scene::ViewportCamera::Through, handle->id});
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    const auto pose = inspect_->host.viewpoint ? inspect_->host.viewpoint() : std::nullopt;
    ImGui::BeginDisabled(!pose || !gate.enabled());
    if (ImGui::Button("Place at the viewpoint") && pose) {
        const auto& p = pose->first;
        const auto& t = pose->second;
        if (!session::callOnce(*client_, "Place " + name, tool::camera_set_rig,
                      json{{"name", name}, {"position", {p[0], p[1], p[2]}}, {"target", {t[0], t[1], t[2]}}}, why)) {
            rigNote_ = "The camera was not moved: " + why;
        }
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (kit::gatedButton("Delete", store_->availability.gate(tool::camera_remove))) {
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
    muted("The camera looks where it travels, so there is no \"aim at selection\" here. Move it with Place at the viewpoint "
          "or the gizmo in the picture.");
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
    ImGui::Separator();
    muted("Lights", false);
    const session::Gate gate = lightEditGate(store_->availability);
    // Add: a new light of a kind, in front of the editor camera, selected.
    if (kit::gatedButton("Add Light...", gate)) {
        ImGui::OpenPopup("##addlight");
    }
    if (ImGui::BeginPopup("##addlight")) {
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
        if (kit::gatedButton("Duplicate", gate)) {
            startLightOp(3, subject.name, subject.name + " Copy");
        }
        ImGui::SameLine();
        if (kit::gatedButton("Remove", gate)) {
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
