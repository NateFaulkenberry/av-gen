// The inspector's rows and headings (ADR-3443): one tree of values, everything in place. A heading opens where it stands
// and the others stay in view; there is no page for a group, no "show more" and no limit, because only the lines in view
// are drawn (and only their values are read). A curated section (a light's, the camera's) and "All values" are drawn by
// the same code from the same lines (ui/edit/param_tree.*).

#include "ui/workspace/inspect_editor.hpp"

#include "ui/inspect/selection_logic.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/property_row.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/tree_state.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"

#include <algorithm>
#include <cmath>

namespace avgen::ui::workspace {

namespace {

constexpr const char* kAll = "all/";

bool switchedOff(const kit::RowFacts* gate) {
    if (gate == nullptr || gate->base.empty()) {
        return false;
    }
    return gate->base[0] < 0.5f && (gate->modulated.empty() || gate->modulated[0] < 0.5f); // a route or a track may switch it on
}

} // namespace

// Under the titles of the headings beside it, past their arrows.
float InspectEditor::rowX(int depth) {
    return static_cast<float>(depth) * kit::metrics().valueIndent + ImGui::GetFontSize() + 6.0f;
}

bool InspectEditor::openNow(const std::string& key, bool byDefault) const {
    return kit::treeState().open(key, byDefault);
}

std::string InspectEditor::lightNamed(const std::string& id) const {
    for (const auto& l : inspect_->model().lights()) { // the id is the sanitised name
        if (edit::lightIdOf(l.name) == id) {
            return l.name;
        }
    }
    return id;
}

void InspectEditor::selectOwner(const edit::Owner& owner) {
    switch (owner.kind) {
    case edit::OwnerKind::Node: store_->select({SelectionRef{SelectionRef::Kind::Node, owner.name}}); break;
    case edit::OwnerKind::Light: store_->select({SelectionRef{SelectionRef::Kind::Light, lightNamed(owner.name)}}); break;
    case edit::OwnerKind::Camera: selectWorld(*store_, WorldSelection{WorldSelection::Kind::Camera, ""}); break;
    case edit::OwnerKind::Environment: selectWorld(*store_, WorldSelection{WorldSelection::Kind::Environment, ""}); break;
    case edit::OwnerKind::None: return;
    }
    searchBuf_[0] = 0;
}

// One line of the panel, from its top left corner. The cursor is left under it.
void InspectEditor::drawHeadingLine(const edit::TreeLine& line, kit::PropertyRowEnv& env) {
    kit::HeadingSpec h;
    h.id = line.key.c_str();
    h.title = line.owner.kind == edit::OwnerKind::Light ? lightNamed(line.owner.name) : line.title;
    h.open = line.open;
    h.strong = line.depth == 0;
    h.count = line.count;
    if (!line.gate.empty()) {
        h.gated = true;
        drawnRows_.push_back(line.gate);
        h.gate = reader_.facts(line.gate);
    }
    switch (line.owner.kind) {
    case edit::OwnerKind::Node:
    case edit::OwnerKind::Light: h.select = "Select " + h.title; break;
    case edit::OwnerKind::Camera: h.select = "Select the camera"; break;
    case edit::OwnerKind::Environment: h.select = "Select the environment"; break;
    case edit::OwnerKind::None: break;
    }
    const kit::HeadingResult r = kit::propertyHeading(h, env);
    if (r.toggled) {
        if (searching_) {
            searchOpen_[line.key] = !line.open; // for this search only: clearing it brings the tree back as it was
            ++searchOpenRevision_;
        } else {
            kit::treeState().set(line.key, !line.open);
        }
    }
    if (r.selected) {
        selectOwner(line.owner);
    }
    if (r.gate.action) {
        applyRowAction(*r.gate.action, line.gate);
    }
}

void InspectEditor::drawLines(std::vector<edit::TreeLine>& lines, kit::PropertyRowEnv& env) {
    const kit::Metrics& m = kit::metrics();
    const bool stacked = kit::rowColumns(env.width).stacked;
    const float usualRow = m.valueRowPitch() * (stacked ? 2.0f : 1.0f);
    const ImVec2 origin(ImGui::GetWindowPos().x - ImGui::GetScrollX(), ImGui::GetWindowPos().y - ImGui::GetScrollY());
    const ImDrawList* dl = ImGui::GetWindowDrawList();
    const float top = dl->GetClipRectMin().y - origin.y;
    const float bottom = dl->GetClipRectMax().y - origin.y;
    const float mouse = ImGui::GetMousePos().y - origin.y;
    const bool hovered = ImGui::IsWindowHovered();
    float y = ImGui::GetCursorPosY();
    for (edit::TreeLine& line : lines) {
        const bool heading = line.kind == edit::TreeLine::Kind::Heading;
        const std::string& name = heading ? line.key : line.row.path;
        const std::string& path = heading ? line.gate : line.row.path;
        if (heading && line.depth == 0 && y > ImGui::GetCursorStartPos().y + 1.0f) {
            y += m.grid; // the first level stands apart
        }
        const float usual = heading ? m.valueRowPitch() : usualRow;
        if (line.height <= 0.0f && !heights_.empty()) {
            if (const auto it = heights_.find(name); it != heights_.end()) {
                line.height = it->second;
            }
        }
        const float height = line.height > 0.0f ? line.height : usual;
        // A row being dragged is drawn wherever it is: a control that stops being drawn never says it was let go.
        const bool held = gesture_.active() && !path.empty() && gesture_.path() == path;
        if (!held && (y + height < top || y > bottom)) {
            y += height;
            continue;
        }
        if (heading) {
            ImGui::SetCursorPos(ImVec2(env.left + static_cast<float>(line.depth) * m.valueIndent, y));
            drawHeadingLine(line, env);
        } else {
            if (hovered && mouse >= y && mouse < y + height) {
                ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(origin.x + env.left, origin.y + y),
                                                          ImVec2(origin.x + env.left + env.width, origin.y + y + height - m.valueRowGap),
                                                          ImGui::GetColorU32(palette().lane, 0.7f), m.radiusFrame);
            }
            ImGui::SetCursorPos(ImVec2(env.left + rowX(line.depth), y));
            env.off = !line.gatedBy.empty() && switchedOff(reader_.facts(line.gatedBy));
            if (!line.gatedBy.empty()) {
                extraPolls_.push_back(line.gatedBy);
            }
            drawRowSpec(line.row, env);
            env.off = false;
        }
        const float drawn = ImGui::GetCursorPosY() - y;
        if (std::abs(drawn - usual) > 0.5f) {
            if (line.height != drawn) {
                heights_[name] = drawn;
            }
            line.height = drawn;
        } else if (line.height > 0.0f) {
            line.height = 0.0f;
            heights_.erase(name);
        }
        y += drawn;
    }
    ImGui::SetCursorPos(ImVec2(env.left, y));
    ImGui::Dummy(ImVec2(0.0f, 0.0f)); // the region is as tall as every line, drawn or not
    ImGui::SetCursorPos(ImVec2(env.left, y)); // what follows goes on from here, a line or something of the caller's
}

// Every value of the project. `depth` 0 when it is all the panel holds, 1 under a heading of its own.
void InspectEditor::drawAllValues(kit::PropertyRowEnv& env, int depth) {
    if (!index_.ready()) {
        kit::muted("Reading the values...");
        return;
    }
    extraPolls_.push_back("camera/mode");
    extraPolls_.push_back("camera/lens/useExplicitFov");
    const auto [mode, explicitFov] = cameraUse();
    const std::string search = searchBuf_;
    const std::uint64_t opened = searching_ ? searchOpenRevision_ : kit::treeState().revision();
    AllValues key{.serial = index_.serial(), .opened = opened, .search = search, .mode = mode, .explicitFov = explicitFov,
                  .depth = depth, .width = env.width};
    if (!(key == allFor_)) {
        edit::TreeLinesOptions o;
        o.keyPrefix = kAll;
        o.depth = depth;
        o.search = search;
        o.isOpen = [this](const std::string& k, bool byDefault) {
            if (!searching_) {
                return openNow(k, byDefault);
            }
            const auto it = searchOpen_.find(k);
            return it == searchOpen_.end() ? byDefault : it->second;
        };
        all_ = edit::treeLines(index_.tree(), o);
        edit::markIgnoredCameraRows(all_.lines, mode, explicitFov);
        allFor_ = std::move(key);
    }
    if (searching_ && all_.values == 0) {
        kit::muted("Nothing matches.");
        return;
    }
    drawLines(all_.lines, env);
}

// The camera's mode and whether its lens uses the field of view: which of its values the picture uses.
std::pair<int, bool> InspectEditor::cameraUse() const {
    const kit::RowFacts* mode = reader_.facts("camera/mode");
    const kit::RowFacts* fov = reader_.facts("camera/lens/useExplicitFov");
    return {mode != nullptr && !mode->base.empty() ? static_cast<int>(std::lround(mode->base[0])) : 1,
            fov == nullptr || fov->base.empty() || fov->base[0] >= 0.5f};
}

void InspectEditor::drawSection(const edit::InspectorSection& section, const std::string& key, kit::PropertyRowEnv& env, bool openByDefault) {
    std::vector<edit::TreeLine> lines = edit::sectionLines(
        section, key, openByDefault, [this](const std::string& k, bool byDefault) { return openNow(k, byDefault); });
    drawLines(lines, env);
}

// A heading with nothing under it but what the caller draws. True while it is open.
bool InspectEditor::drawHeading(const std::string& title, const std::string& key, std::size_t count, kit::PropertyRowEnv& env,
                                bool openByDefault) {
    std::vector<edit::TreeLine> lines(1);
    lines[0].kind = edit::TreeLine::Kind::Heading;
    lines[0].key = key;
    lines[0].title = title;
    lines[0].count = count;
    lines[0].open = openNow(key, openByDefault);
    drawLines(lines, env);
    return lines[0].open;
}

// The search and "collapse all", above the part that scrolls.
void InspectEditor::drawSearchBox() {
    const kit::Metrics& m = kit::metrics();
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(m.itemSpacingX, (m.valueRowHeight - ImGui::GetFontSize()) * 0.5f));
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - m.valueRowHeight - m.grid);
    ImGui::InputTextWithHint("##inspector.search", "Search every value", searchBuf_, sizeof(searchBuf_));
    ImGui::PopStyleVar();
    if (ImGui::IsItemFocused() && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        searchBuf_[0] = 0;
    }
    ImGui::SameLine(0.0f, m.grid);
    session::Gate gate = session::Gate::ok();
    if (searchBuf_[0] != 0 || !kit::treeState().anyOpen(kAll)) {
        gate = session::Gate{session::GateState::Disabled, "Nothing to close", {}};
    }
    if (kit::iconButton("collapse", kit::icon::kCollapseAll, "Close every heading", gate, 0, ImVec2(m.valueRowHeight, m.valueRowHeight))) {
        kit::treeState().forget(kAll);
    }
    const bool searching = searchBuf_[0] != 0;
    if (!searching && searching_) {
        searchOpen_.clear();
        ++searchOpenRevision_;
    }
    searching_ = searching;
}

} // namespace avgen::ui::workspace
