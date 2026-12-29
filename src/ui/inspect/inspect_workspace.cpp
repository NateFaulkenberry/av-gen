#include "ui/inspect/inspect_workspace.hpp"

#include "core/log.hpp"
#include "ui/inspect/selection_logic.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/call_once.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/theme.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <cstdio>
#include <string_view>

#include <algorithm>

namespace avgen::ui::inspect {

namespace {

constexpr const char* kOutlineWindow = "Outline###inspect.outline";
constexpr const char* kInspectorWindow = "Inspector###inspect.inspector";
constexpr const char* kAssetsWindow = "Assets###inspect.assets";
constexpr const char* kStemsWindow = "Stems###inspect.stems";
constexpr const char* kProblemsWindow = "Problems###inspect.problems";
constexpr const char* kHistoryWindow = "History###inspect.history";
constexpr const char* kTimelineWindow = "Timeline###inspect.timeline";
constexpr const char* kLayersWindow = "Layers###inspect.layers";
constexpr const char* kCanvasWindowName = "Viewport###inspect.canvas";
constexpr const char* kTransportWindow = "Transport###inspect.transport";

using Subject = studio::InspectedSubject;

void muted(std::string_view text, bool wrap = false) {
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

void heading(std::string_view text) {
    kit::StrongScope strong;
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
}

// A fact row: the label muted, the value beside it, wrapped.
// The value column: 150 px, or past a longer label.
float valueColumn(std::string_view label) {
    return std::max(150.0f, ImGui::CalcTextSize(label.data(), label.data() + label.size()).x + 12.0f);
}

void fact(std::string_view label, std::string_view value) {
    muted(label);
    ImGui::SameLine(valueColumn(label));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(value.data(), value.data() + value.size());
    ImGui::PopTextWrapPos();
}

void notInBuild(std::string_view label) {
    muted(label);
    ImGui::SameLine(valueColumn(label));
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textDisabled);
    ImGui::TextUnformatted("not available");
    ImGui::PopStyleColor();
}

void sectionGap() {
    ImGui::Dummy(ImVec2(0.0f, 4.0f));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
}

bool beginRegion(const char* name, bool* visible, ImGuiDockNodeFlags extra = 0) {
    ImGuiWindowClass cls;
    cls.DockNodeFlagsOverrideSet = ImGuiDockNodeFlags_NoWindowMenuButton | extra;
    ImGui::SetNextWindowClass(&cls);
    const bool open = ImGui::Begin(name, nullptr, ImGuiWindowFlags_NoCollapse);
    if (visible != nullptr) {
        *visible = open && !ImGui::IsWindowCollapsed();
    }
    return open;
}

PickModifier modifierNow() {
    const ImGuiIO& io = ImGui::GetIO();
    if (io.KeySuper || io.KeyCtrl) {
        return PickModifier::Toggle;
    }
    if (io.KeyShift) {
        return PickModifier::Add;
    }
    return PickModifier::Replace;
}

const char* viewLabel(const scene::ViewportView& v, const std::vector<scene::CameraRig>& rigs, bool forced) {
    static std::string label;
    if (forced || v.showsFilm()) {
        label = forced ? "Film (an output is watching)" : "Film camera";
    } else if (v.mode == scene::ViewportCamera::Editor) {
        label = "Editor viewpoint";
    } else {
        label = "Through: (gone)";
        for (const scene::CameraRig& r : rigs) {
            if (r.id == v.camera) {
                label = "Through: " + r.name;
            }
        }
    }
    return label.c_str();
}

// The label in the room there is: whole, else its short form ("Editor", "Film", the camera's own name), else that cut
// with an ellipsis. The button gives way so the controls after it are never pushed past the viewport's edge.
std::string fitViewLabel(const std::string& full, float room) {
    const auto fits = [room](const std::string& s) { return ImGui::CalcTextSize(s.c_str()).x <= room; };
    if (fits(full)) {
        return full;
    }
    constexpr std::string_view kThrough = "Through: ";
    std::string text = full.starts_with(kThrough) ? full.substr(kThrough.size()) : full.substr(0, full.find(' '));
    if (fits(text)) {
        return text;
    }
    while (text.size() > 1 && !fits(text + "\xe2\x80\xa6")) {
        // One whole UTF-8 character at a time.
        while (text.size() > 1 && (static_cast<unsigned char>(text.back()) & 0xC0) == 0x80) {
            text.pop_back();
        }
        text.pop_back();
    }
    return text + "\xe2\x80\xa6";
}

} // namespace

InspectWorkspace::InspectWorkspace(session::SessionClient& client, studio::StudioStore& store)
    : model_(client, store), store_(&store), client_(&client), strip_(std::make_unique<workspace::TransportStrip>(client, store)) {}

void InspectWorkspace::update(Clock::time_point now) {
    ++frame_;
    if (store_->workspace.generation != generation_) {
        generation_ = store_->workspace.generation;
        view_ = OutlineView{};
        search_[0] = '\0';
        assetSearch_[0] = '\0';
        scrollTo_.clear();
        status_.clear();
    }
    const bool current = store_->workspace.current == shell::WorkspaceId::Inspect;
    // Go to's finder runs from any workspace, for the frames the palette asks.
    const bool finding = frame_ <= findAskedFrame_ + 1;
    if (!current && !finding) {
        return;
    }
    Visible v = current ? visible_ : Visible{};
    model_.update(now, v);
}

void InspectWorkspace::revealNode(const std::string& node) {
    if (openNodeInInspect(*store_, node)) {
        scrollTo_ = node;
    }
}

void InspectWorkspace::openAsset(const std::string& id) {
    store_->inspect(Subject{Subject::Kind::Asset, {}, id, {}});
    (void)store_->setWorkspace(shell::WorkspaceId::Inspect);
    bottomWanted_ = Bottom::Assets;
}

void InspectWorkspace::setOutlineSearch(const std::string& text) {
    std::snprintf(search_, sizeof(search_), "%s", text.c_str());
    view_.search = search_;
}

void InspectWorkspace::searchAssets(const std::string& text) {
    std::snprintf(assetSearch_, sizeof(assetSearch_), "%s", text.c_str());
    model_.setAssetQuery(assetSearch_, Clock::now() - InspectModel::kSearchDebounce);
    bottomWanted_ = Bottom::Assets;
}

// ---- layout ------------------------------------------------------------------------------------------------------

void InspectWorkspace::buildLayout(ImGuiID dockspace) {
    ImGui::DockBuilderRemoveNode(dockspace);
    ImGui::DockBuilderAddNode(dockspace, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(dockspace, ImGui::GetMainViewport()->WorkSize);
    ImGuiID centre = dockspace;
    ImGuiID left = 0;
    ImGuiID right = 0;
    ImGuiID bottom = 0;
    ImGuiID leftBelow = 0;
    ImGui::DockBuilderSplitNode(centre, ImGuiDir_Left, 0.20f, &left, &centre);
    // The Layers panel sits under the outline, always in view: it is a quick switch, not a tab to go and find.
    ImGui::DockBuilderSplitNode(left, ImGuiDir_Down, 0.28f, &leftBelow, &left);
    ImGui::DockBuilderSplitNode(centre, ImGuiDir_Right, 0.28f, &right, &centre);
    ImGui::DockBuilderSplitNode(centre, ImGuiDir_Down, 0.30f, &bottom, &centre);
    ImGuiID strip = 0;
    ImGui::DockBuilderSplitNode(centre, ImGuiDir_Down, 0.07f, &strip, &centre);
    ImGui::DockBuilderDockWindow(kTransportWindow, strip);
    ImGui::DockBuilderDockWindow(kLayersWindow, leftBelow);
    ImGui::DockBuilderDockWindow(kOutlineWindow, left);
    ImGui::DockBuilderDockWindow(kInspectorWindow, right);
    ImGui::DockBuilderDockWindow(kCanvasWindowName, centre);
    // The tab docked last is the one that comes to the front, so Assets is docked after the others.
    ImGui::DockBuilderDockWindow(kStemsWindow, bottom);
    ImGui::DockBuilderDockWindow(kProblemsWindow, bottom);
    ImGui::DockBuilderDockWindow(kHistoryWindow, bottom);
    ImGui::DockBuilderDockWindow(kTimelineWindow, bottom);
    ImGui::DockBuilderDockWindow(kAssetsWindow, bottom);
    // The tab group opens on Assets (a fresh layout and a reset); a tab the person chose later is saved with the layout
    // and wins, because this runs only when the layout is built.
    if (ImGuiDockNode* group = ImGui::DockBuilderGetNode(bottom); group != nullptr) {
        group->SelectedTabId = ImHashStr(kAssetsWindow);
    }
    ImGui::DockBuilderFinish(dockspace);
    // Docking brings the tab docked last (or none) to the front, so Assets is also focused by name for the first
    // frames after the layout is built.
    assetsFrontFrames_ = 4;
}

void InspectWorkspace::syncOutlineSelection() {
    // A selection made elsewhere (the viewport, Go to, a used-by row) is revealed in the outline.
    if (store_->workspace.project.selectionVersion != seenSelection_) {
        seenSelection_ = store_->workspace.project.selectionVersion;
        const SelectionRef& primary = store_->workspace.project.selection.primaryRef();
        if (primary.kind == SelectionRef::Kind::Node && !primary.name.empty()) {
            scrollTo_ = primary.name;
        }
    }
}

// The viewport is the one panel that must always be showing: a panel dropped onto its tab strip would tab the viewport
// behind it and the picture would stop. Its node takes no panels over it (they split beside it instead), and a panel
// that is already sharing the node (a saved layout, or a drop before this rule was set) goes to the bottom group.
void InspectWorkspace::keepViewportInCentre() {
    ImGuiWindow* canvas = ImGui::FindWindowByName(kCanvasWindowName);
    if (canvas == nullptr || canvas->DockNode == nullptr) {
        return;
    }
    ImGuiDockNode* centre = canvas->DockNode;
    centre->SetLocalFlags(centre->LocalFlags | ImGuiDockNodeFlags_NoTabBar | ImGuiDockNodeFlags_NoDockingOverMe);
    if (centre->Windows.Size <= 1) {
        return;
    }
    ImGuiID home = 0;
    if (const ImGuiWindow* assets = ImGui::FindWindowByName(kAssetsWindow); assets != nullptr) {
        home = assets->DockNode != nullptr ? assets->DockNode->ID : assets->DockId;
    }
    for (int i = centre->Windows.Size - 1; i >= 0; --i) {
        ImGuiWindow* w = centre->Windows[i];
        if (w != nullptr && w != canvas && home != 0 && home != centre->ID) {
            ImGui::DockBuilderDockWindow(w->Name, home);
        }
    }
}

void InspectWorkspace::draw(ImGuiID dockspace, bool rebuildLayout) {
    const ImGuiDockNode* node = ImGui::DockBuilderGetNode(dockspace);
    // A layout saved before the transport strip existed has no place for it: rebuilt once, so the strip is docked under
    // the viewport rather than floating.
    const bool stripUnplaced = !stripSeen_ && ImGui::FindWindowByName(kTransportWindow) == nullptr &&
                               ImGui::FindWindowSettingsByID(ImHashStr(kTransportWindow)) == nullptr;
    stripSeen_ = true;
    if (rebuildLayout || stripUnplaced || node == nullptr || (node->IsLeafNode() && node->Windows.Size == 0)) {
        buildLayout(dockspace);
    }
    keepViewportInCentre();
    store_->syncSelection();
    syncOutlineSelection();
    if (editor != nullptr) {
        editor->beginFrame();
    }
    // F and Shift-F are the application's viewport keys (handleEditorShortcut), the same call as the buttons.
    Visible v;
    if (host.drawCanvas) {
        // Docked by name in buildLayout, so no node id is needed here.
        host.drawCanvas(0, [this](const CanvasRect& image) { return drawViewportOverlay(image); });
    }
    bool shown = false;
    if (beginRegion(kOutlineWindow, &shown)) {
        v.outline = shown;
        drawOutline();
    }
    ImGui::End();
    {
        const std::string title = (draft != nullptr ? ui::draft::layersTitle(draft->model().report()) : std::string("Layers")) + "###inspect.layers";
        if (beginRegion(title.c_str(), &shown) && shown) {
            drawLayers();
        }
        ImGui::End();
    }
    if (beginRegion(kInspectorWindow, &shown)) {
        v.inspector = shown;
        drawInspector();
    }
    ImGui::End();
    if (bottomWanted_ == Bottom::Assets || (assetsFrontFrames_ > 0 && !bottomWanted_)) {
        ImGui::SetNextWindowFocus();
    }
    if (assetsFrontFrames_ > 0) {
        --assetsFrontFrames_;
    }
    if (beginRegion(kAssetsWindow, &shown)) {
        v.assets = shown;
        drawAssets();
    }
    ImGui::End();
    const auto tab = [&](const char* name, Bottom which, bool* visible, const std::function<void()>& body) {
        if (bottomWanted_ == which) {
            ImGui::SetNextWindowFocus();
        }
        bool open = false;
        if (beginRegion(name, &open) && open) {
            if (!store_->session.projectOpen()) {
                kit::emptyState(kit::icon::kInspect, "No project", "Open a project to see this.");
            } else if (editor != nullptr) {
                body();
            }
        }
        if (visible != nullptr) {
            *visible = open;
        }
        ImGui::End();
    };
    tab(kStemsWindow, Bottom::Stems, &v.stems, [&] { editor->drawStems(); });
    tab(kProblemsWindow, Bottom::Problems, nullptr, [&] { editor->drawProblems(); });
    tab(kHistoryWindow, Bottom::History, nullptr, [&] { editor->drawHistory(); });
    tab(kTimelineWindow, Bottom::Timeline, nullptr, [&] { editor->drawTimeline(); });
    if (beginRegion(kTransportWindow, &shown, ImGuiDockNodeFlags_NoTabBar | ImGuiDockNodeFlags_NoResize)) {
        strip_->draw(host.transportHooks);
    }
    ImGui::End();
    bottomWanted_.reset();
    visible_ = v;
    if (editor != nullptr) {
        editor->endFrame();
    }
}

// ---- the viewport's toolbar and overlay ----------------------------------------------------------------------------

bool InspectWorkspace::drawViewportOverlay(const CanvasRect& image) {
    // "Where in frame?": the probe's rectangle over the picture, for the node it was asked about.
    const bool* cleanNow = host.cleanView ? host.cleanView() : nullptr;
    if (const auto& p = model_.probe(); p && p->known && p->onScreen && !(cleanNow != nullptr && *cleanNow)) {
        const SelectionRef& primary = store_->workspace.project.selection.primaryRef();
        if (primary.name == model_.probeNode()) {
            ImDrawList* list = ImGui::GetWindowDrawList();
            const ImVec2 a(image.x + std::clamp(p->left, 0.0f, 1.0f) * image.width,
                           image.y + std::clamp(p->top, 0.0f, 1.0f) * image.height);
            const ImVec2 b(image.x + std::clamp(p->right, 0.0f, 1.0f) * image.width,
                           image.y + std::clamp(p->bottom, 0.0f, 1.0f) * image.height);
            list->AddRect(a, b, palette().accent, 0.0f, 0, 2.0f);
            list->AddText(ImVec2(a.x + 4.0f, std::max(image.y, a.y - ImGui::GetTextLineHeight() - 2.0f)),
                          palette().accent, ("in frame: " + primary.name).c_str());
        }
    }
    // The toolbar: the viewpoint menu (Editor / Film / Through), frame selection and frame all. Studio-owned: no
    // Session call, never camera.set.
    // D2: a "Render this view" still goes under the toolbar; the toolbar and the badges draw over it.
    const bool onStill = draft != nullptr && draft->drawStill(image);
    ImGui::SetCursorScreenPos(ImVec2(image.x + 8.0f, image.y + 8.0f));
    const std::vector<scene::CameraRig> rigs = host.rigs ? host.rigs() : std::vector<scene::CameraRig>{};
    const scene::ViewportView v = host.view ? host.view() : scene::ViewportView{};
    const bool forced = host.viewForced && host.viewForced();
    ImGui::PushStyleColor(ImGuiCol_Button, palette().raised);
    const std::string chevron = fmt::format(" {}", kit::icon::kChevronDown);
    const float viewRoom = image.width - 16.0f - toolbarRest_ - ImGui::GetStyle().FramePadding.x * 2.0f -
                           ImGui::CalcTextSize(chevron.c_str()).x;
    if (ImGui::Button((fitViewLabel(viewLabel(v, rigs, forced), viewRoom) + chevron + "###inspect-view").c_str())) {
        ImGui::OpenPopup("inspect-viewpoint");
    }
    const float viewRight = ImGui::GetItemRectMax().x;
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("What the viewport shows. Looking around never moves the film's camera: in the "
                          "film's own view, a drag or F switches to the editor viewpoint first.");
    }
    if (ImGui::BeginPopup("inspect-viewpoint")) {
        if (ImGui::MenuItem("Editor viewpoint", nullptr, v.mode == scene::ViewportCamera::Editor) && host.setView) {
            host.setView({scene::ViewportCamera::Editor, scene::kNoCamera});
        }
        if (ImGui::MenuItem("Film camera", nullptr, v.showsFilm()) && host.setView) {
            host.setView({});
        }
        if (ImGui::BeginMenu("Through", !rigs.empty())) {
            for (const scene::CameraRig& rig : rigs) {
                const bool on = v.mode == scene::ViewportCamera::Through && v.camera == rig.id;
                if (ImGui::MenuItem(rig.name.c_str(), nullptr, on) && host.setView) {
                    host.setView({scene::ViewportCamera::Through, rig.id});
                }
            }
            ImGui::EndMenu();
        }
        ImGui::EndPopup();
    }
    if (draft != nullptr) {
        draft->drawToolbar(); // the Full | Draft switch and Render this view
    }
    ImGui::SameLine();
    const bool any = !store_->workspace.project.selection.empty();
    ImGui::BeginDisabled(!any);
    if (ImGui::Button("Frame") && host.frame) {
        host.frame(false);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Frame All") && host.frame) {
        host.frame(true);
    }
    // The gizmo's mode. Rotate has no key here (E is fly-up while the pointer is over the picture), so it is a button.
    if (ui::GizmoMode* mode = host.gizmoMode ? host.gizmoMode() : nullptr; mode != nullptr) {
        for (const ui::GizmoMode m : {ui::GizmoMode::Move, ui::GizmoMode::Rotate, ui::GizmoMode::Scale}) {
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Button, *mode == m ? palette().selected : palette().raised);
            if (ImGui::Button(fmt::format("{}##gizmo-{}", m == ui::GizmoMode::Move ? "Move" : m == ui::GizmoMode::Rotate ? "Rotate" : "Scale", static_cast<int>(m)).c_str())) {
                *mode = m;
            }
            ImGui::PopStyleColor();
        }
    }
    // The clean view and the movement keys.
    bool* clean = host.cleanView ? host.cleanView() : nullptr;
    ImGui::SameLine();
    if (clean != nullptr) {
        ImGui::PushStyleColor(ImGuiCol_Button, *clean ? palette().selected : palette().raised);
        if (ImGui::Button("Clean  H")) {
            *clean = !*clean;
        }
        ImGui::PopStyleColor();
        ImGui::SameLine();
    }
    if (ImGui::Button("Keys")) {
        tipShown_ = !tipShown_;
    }
    toolbarRest_ = ImGui::GetItemRectMax().x - viewRight;
    ImGui::PopStyleColor();
    // The movement keys along the bottom edge, wrapped to the viewport's width; the x puts it away (the Keys button brings it back).
    bool onTip = false;
    if (tipShown_) {
        const char* text = "WASD fly  \xc2\xb7  Q/E down/up  \xc2\xb7  Arrows nudge  \xc2\xb7  1-4 tools  \xc2\xb7  Shift/Alt speed  \xc2\xb7  Drag look  \xc2\xb7  Scroll zoom  \xc2\xb7  Cmd+click note  \xc2\xb7  Right-click menu  \xc2\xb7  F frame  \xc2\xb7  H clean";
        const float pad = 6.0f;
        const float wrap = std::max(80.0f, image.width - 16.0f - pad * 2.0f - 22.0f);
        const ImVec2 size = ImGui::CalcTextSize(text, nullptr, false, wrap);
        const ImVec2 a(image.x + 8.0f, image.y + image.height - size.y - pad * 2.0f - 8.0f);
        const ImVec2 b(a.x + size.x + pad * 2.0f + 22.0f, a.y + size.y + pad * 2.0f);
        ImDrawList* list = ImGui::GetWindowDrawList();
        list->AddRectFilled(a, b, palette().panel, 4.0f);
        list->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(a.x + pad, a.y + pad), palette().textMuted, text,
                      nullptr, wrap);
        ImGui::SetCursorScreenPos(ImVec2(b.x - 22.0f, a.y + 2.0f));
        if (ImGui::Button("x##keys-tip", ImVec2(20.0f, 0.0f))) {
            tipShown_ = false;
        }
        onTip = ImGui::IsItemHovered();
    }
    // D2: the badge row, below the toolbar's line.
    const bool onBadges =
        draft != nullptr && draft->drawBadges(image, image.y + 8.0f + ImGui::GetFrameHeight() + 6.0f);
    const bool onToolbar = onTip || ImGui::IsAnyItemHovered() || ImGui::IsPopupOpen("inspect-viewpoint") ||
                           ImGui::IsPopupOpen("inspect-viewport-menu") || onBadges || onStill;
    // Right-click on the picture: a menu, unless the press travelled (a right-drag does nothing).
    {
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        const bool over = image.hovered && !onToolbar && image.contains(mouse.x, mouse.y);
        if (updateContextClick(contextClick_, over && ImGui::IsMouseClicked(ImGuiMouseButton_Right),
                               ImGui::IsMouseReleased(ImGuiMouseButton_Right), mouse.x, mouse.y)) {
            menuAt_ = mouse;
            ImGui::OpenPopup("inspect-viewport-menu");
        }
        if (ImGui::BeginPopup("inspect-viewport-menu")) {
            if (ImGui::MenuItem("Frame selection", "F", false, !store_->workspace.project.selection.empty()) && host.frame) {
                host.frame(false);
            }
            if (ImGui::MenuItem("Add note here", "Cmd+Click", false, static_cast<bool>(host.noteHere))) {
                host.noteHere(image, menuAt_.x, menuAt_.y);
            }
            if (ImGui::MenuItem("Reset view", "Shift+F") && host.frame) {
                host.frame(true);
            }
            ImGui::EndPopup();
        }
    }
    // C1: the notes over the picture (after the toolbar, so its hover is known).
    const bool onNote = host.notesOverlay && host.notesOverlay(image);
    return onToolbar || onNote;
}

// ---- the outline ---------------------------------------------------------------------------------------------------

void InspectWorkspace::drawOutline() {
    if (!store_->session.projectOpen()) {
        kit::emptyState(kit::icon::kInspect, "No project", "Open a project to inspect its scene.");
        return;
    }
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::InputTextWithHint("##outline-search", "Search nodes", search_, sizeof(search_))) {
        view_.search = search_;
    }
    const OutlineTree& tree = model_.tree();
    // Kind chips, from the kinds present.
    for (const auto& [kind, count] : tree.kindCounts()) {
        const bool on = view_.kinds.contains(kind);
        const std::string label = fmt::format("{} {}", kind, withCommas(count));
        if (kit::chip(("kind-" + kind).c_str(), label, on ? palette().selected : 0,
                      on ? palette().text : palette().textMuted, "Show only this kind (click again to clear)")) {
            if (on) {
                view_.kinds.erase(kind);
            } else {
                view_.kinds.insert(kind);
            }
        }
        ImGui::SameLine();
        if (ImGui::GetContentRegionAvail().x < 90.0f) {
            ImGui::NewLine();
        }
    }
    ImGui::NewLine();

    if (!model_.summaryKnown()) {
        if (const auto& e = model_.summaryError()) {
            if (e->code == ai::ToolErrorCode::Unavailable) {
                muted("This scene has no named nodes.", true);
            } else {
                kit::errorBlock(ai::toolErrorCodeName(e->code), e->message, e->recovery);
            }
        } else {
            muted("Reading the scene...");
        }
        return;
    }
    if (const auto& e = model_.summaryError()) {
        muted("Showing the last good outline: " + e->message, true); // A3 4.5: stale, marked
    }
    if (tree.size() == 0) {
        kit::emptyState(kit::icon::kInspect, "No scene in this project",
                        "Ask an agent in Create, or add something here.");
        return;
    }
    const bool filtering = !view_.search.empty() || !view_.kinds.empty();
    if (!scrollTo_.empty()) {
        ImGui::SetNextItemOpen(true, ImGuiCond_Always); // a selection made elsewhere is revealed
    }
    const std::string header = fmt::format("Objects  {}###objects", withCommas(tree.size()));
    view_.rootsOpen = ImGui::TreeNodeEx(header.c_str(), ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_DefaultOpen |
                                                            ImGuiTreeNodeFlags_NoTreePushOnOpen);
    if (view_.rootsOpen || filtering) {
        drawOutlineRows();
    }
    // Lights, cameras, the environment and the stems: the rest of what is in the scene.
    const std::vector<InspectModel::LightRow>& lights = model_.lights();
    if (ImGui::TreeNodeEx(fmt::format("Lights  {}###lights", lights.size()).c_str(), ImGuiTreeNodeFlags_SpanAvailWidth)) {
        for (const InspectModel::LightRow& l : lights) {
            if (l.derived) {
                ImGui::PushStyleColor(ImGuiCol_Text, palette().textDisabled);
                ImGui::TextUnformatted((l.name + "  (" + l.type + ", derived, read-only)").c_str());
                ImGui::PopStyleColor();
                continue;
            }
            const SelectionRef ref{SelectionRef::Kind::Light, l.name};
            if (ImGui::Selectable((l.name + "##light").c_str(), store_->workspace.project.selection.contains(ref))) {
                selectFromOutline(*store_, ref, modifierNow());
                if (host.frame) {
                    host.frame(false);
                }
            }
        }
        ImGui::TreePop();
    }
    const std::vector<scene::CameraRig> rigs = host.rigs ? host.rigs() : std::vector<scene::CameraRig>{};
    const bool camerasOpen = ImGui::TreeNodeEx(fmt::format("Cameras  {}###cameras", rigs.size()).c_str(), ImGuiTreeNodeFlags_SpanAvailWidth);
    // G-9: the Cameras panel's survivors. Add a camera where the viewport looks; on a camera, look through it, place it
    // at the viewpoint, delete it. One tool call, one undo entry each.
    if (ImGui::BeginPopupContextItem("##cameras.menu")) {
        const session::Gate add = store_->availability.gate(session::tool::camera_add);
        if (!add.enabled()) {
            ImGui::BeginDisabled();
        }
        if (ImGui::MenuItem("Add Camera at the Viewpoint")) {
            addCameraAtViewpoint();
        }
        if (!add.enabled()) {
            ImGui::EndDisabled();
            if (!add.reason.empty()) {
                muted(add.reason, true);
            }
        }
        ImGui::EndPopup();
    }
    if (camerasOpen) {
        for (const scene::CameraRig& rig : rigs) {
            const SelectionRef ref{SelectionRef::Kind::Camera, rig.name};
            if (ImGui::Selectable((rig.name + "##camera").c_str(), store_->workspace.project.selection.contains(ref))) {
                selectFromOutline(*store_, ref, modifierNow());
                if (host.frame) {
                    host.frame(false);
                }
            }
            if (rig.id != scene::kMainCamera && ImGui::BeginPopupContextItem(("##camera.menu." + rig.name).c_str())) {
                drawRigMenu(rig);
                ImGui::EndPopup();
            }
        }
        ImGui::TreePop();
    }
    if (!cameraNote_.empty()) {
        muted(cameraNote_);
    }
    const bool envOn = store_->workspace.project.subject.kind == Subject::Kind::Element &&
                       store_->workspace.project.subject.element == "environment";
    if (ImGui::Selectable("Environment##env", envOn)) {
        selectWorld(*store_, WorldSelection{WorldSelection::Kind::Environment, ""});
    }
    const std::string stems = fmt::format("Audio stems  {}##stems", model_.stems().size());
    if (ImGui::Selectable(stems.c_str(), store_->workspace.project.subject.kind == Subject::Kind::Stem)) {
        bottomWanted_ = Bottom::Stems;
    }
}

// G-9. A camera where the viewport looks, named by the tool ("Camera N"), then selected.
void InspectWorkspace::addCameraAtViewpoint() {
    nlohmann::json args = nlohmann::json::object();
    if (const auto pose = host.viewpoint ? host.viewpoint() : std::nullopt) {
        args["position"] = {pose->first[0], pose->first[1], pose->first[2]};
        args["target"] = {pose->second[0], pose->second[1], pose->second[2]};
    }
    std::string why;
    if (session::callOnce(*client_, "Add camera", session::tool::camera_add, args, why)) {
        cameraNote_.clear();
        if (host.rigs) { // the call ran inline, so the new camera is the one with the highest id
            const std::vector<scene::CameraRig> rigs = host.rigs();
            const scene::CameraRig* added = nullptr;
            for (const scene::CameraRig& r : rigs) {
                if (added == nullptr || r.id > added->id) {
                    added = &r;
                }
            }
            if (added != nullptr) {
                store_->select({SelectionRef{SelectionRef::Kind::Camera, added->name}});
            }
        }
    } else {
        cameraNote_ = "The camera was not added: " + why;
    }
}

void InspectWorkspace::drawRigMenu(const scene::CameraRig& rig) {
    const scene::ViewportView v = host.view ? host.view() : scene::ViewportView{};
    const bool through = v.mode == scene::ViewportCamera::Through && v.camera == rig.id;
    if (ImGui::MenuItem(through ? "Stop looking through" : "Look through", nullptr, false, static_cast<bool>(host.setView))) {
        host.setView(through ? scene::ViewportView{} : scene::ViewportView{scene::ViewportCamera::Through, rig.id});
    }
    const auto pose = host.viewpoint ? host.viewpoint() : std::nullopt;
    const session::Gate edit = store_->availability.gate(session::tool::camera_set_rig);
    std::string why;
    if (ImGui::MenuItem("Place at the viewpoint", nullptr, false, pose.has_value() && edit.enabled()) && pose) {
        const nlohmann::json args{{"name", rig.name},
                                  {"position", {pose->first[0], pose->first[1], pose->first[2]}},
                                  {"target", {pose->second[0], pose->second[1], pose->second[2]}}};
        cameraNote_ = session::callOnce(*client_, "Place " + rig.name, session::tool::camera_set_rig, args, why)
                          ? std::string{}
                          : "The camera was not moved: " + why;
    }
    const session::Gate remove = store_->availability.gate(session::tool::camera_remove);
    if (ImGui::MenuItem("Delete", nullptr, false, remove.enabled())) {
        if (session::callOnce(*client_, "Delete " + rig.name, session::tool::camera_remove, nlohmann::json{{"name", rig.name}}, why)) {
            cameraNote_.clear();
            store_->clearSelection();
        } else {
            cameraNote_ = "The camera was not deleted: " + why;
        }
    }
}

void InspectWorkspace::drawOutlineRows() {
    const OutlineTree& tree = model_.tree();
    if (!scrollTo_.empty() && view_.search.empty() && view_.kinds.empty()) {
        tree.reveal(scrollTo_, view_);
    }
    const std::vector<OutlineTree::Row> rows = tree.rows(view_);
    const bool filtering = !view_.search.empty() || !view_.kinds.empty();
    if (filtering && rows.empty()) {
        muted(fmt::format("No node named \"{}\".", view_.search), true);
        if (!view_.search.empty() && ImGui::Button("Search Assets for It")) {
            std::snprintf(assetSearch_, sizeof(assetSearch_), "%s", view_.search.c_str());
            model_.setAssetQuery(view_.search, Clock::now());
            bottomWanted_ = Bottom::Assets;
        }
        return;
    }
    if (filtering) {
        muted(fmt::format("{} of {} nodes", withCommas(rows.size()), withCommas(tree.size())));
    }
    const ImGuiStyle& style = ImGui::GetStyle();
    const float rowH = ImGui::GetTextLineHeightWithSpacing();
    // As tall as its rows, up to 70% of the panel: a short scene must not push Lights, Cameras, Environment and
    // Audio stems below the fold under an empty box.
    const float fit = std::max(1.0f, static_cast<float>(rows.size())) * rowH + style.ItemSpacing.y;
    const float listH = std::min(fit, std::max(rowH * 4.0f, ImGui::GetContentRegionAvail().y * 0.70f));
    if (!ImGui::BeginChild("##outline-rows", ImVec2(0.0f, listH), ImGuiChildFlags_None)) {
        ImGui::EndChild();
        return;
    }
    // Scroll a revealed selection into view.
    if (!scrollTo_.empty()) {
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].type == OutlineTree::Row::Type::Node && tree.node(rows[i].node).name == scrollTo_) {
                const float y = static_cast<float>(i) * rowH;
                const float top = ImGui::GetScrollY();
                const float h = ImGui::GetWindowHeight();
                if (y < top || y + rowH > top + h) {
                    ImGui::SetScrollY(std::max(0.0f, y - h * 0.4f));
                }
                break;
            }
        }
        scrollTo_.clear();
    }
    const studio::ProjectWorkspaceState& state = store_->workspace.project;
    ImGuiListClipper clipper; // only the visible rows are drawn: 1,281 nodes cost a screenful
    clipper.Begin(static_cast<int>(rows.size()), rowH);
    rowsDrawn_ = 0;
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const OutlineTree::Row& r = rows[static_cast<std::size_t>(i)];
            ++rowsDrawn_;
            ImGui::PushID(i);
            const float indent = static_cast<float>(r.depth) * style.IndentSpacing;
            if (r.type == OutlineTree::Row::Type::More) {
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + indent + style.IndentSpacing);
                const std::string label = fmt::format("Show {} more of {}", std::min(r.remaining, kLazyChildren),
                                                      withCommas(r.remaining));
                if (ImGui::SmallButton(label.c_str())) {
                    const std::string& parent = tree.node(r.node).name;
                    std::size_t& shown = view_.shown[parent];
                    shown = std::max(shown, kLazyChildren) + kLazyChildren;
                }
                ImGui::PopID();
                continue;
            }
            const NodeRow& n = tree.node(r.node);
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + indent);
            if (r.childCount > 0) {
                if (ImGui::ArrowButton("##open", r.open ? ImGuiDir_Down : ImGuiDir_Right)) {
                    if (r.open) {
                        view_.open.erase(n.name);
                    } else {
                        view_.open.insert(n.name);
                    }
                }
                ImGui::SameLine();
            } else {
                ImGui::Dummy(ImVec2(ImGui::GetFrameHeight(), rowH - style.ItemSpacing.y));
                ImGui::SameLine();
            }
            const SelectionRef ref{SelectionRef::Kind::Node, n.name};
            const bool selected = state.selection.contains(ref);
            std::string label = n.name;
            if (r.childCount > 0) {
                label += fmt::format("  ({})", withCommas(r.childCount));
            }
            if (!n.visible) {
                ImGui::PushStyleColor(ImGuiCol_Text, palette().textDisabled);
            }
            if (ImGui::Selectable((label + "##row").c_str(), selected, ImGuiSelectableFlags_AllowDoubleClick)) {
                selectFromOutline(*store_, ref, modifierNow());
                if (host.frame) {
                    host.frame(false); // a click brings it into focus: the camera glides to frame the selection
                }
            }
            if (!n.visible) {
                ImGui::PopStyleColor();
            }
            if (ImGui::BeginPopupContextItem("##row-menu")) {
                if (ImGui::MenuItem("Inspect")) {
                    store_->select({ref});
                }
                if (ImGui::MenuItem("Frame", "F")) {
                    store_->select({ref});
                    if (host.frame) {
                        host.frame(false);
                    }
                }
                if (ImGui::MenuItem("Copy name") && host.copy) {
                    host.copy(n.name);
                }
                ImGui::EndPopup();
            }
            // The kind (and, in a search, where it is), right-aligned and muted.
            std::string right = n.kind;
            if (filtering) {
                if (const std::string crumb = tree.breadcrumb(r.node); !crumb.empty()) {
                    right = crumb + " \xc2\xb7 " + right;
                }
            }
            const float w = ImGui::CalcTextSize(right.c_str()).x;
            ImGui::SameLine(std::max(ImGui::GetCursorPosX(), ImGui::GetWindowContentRegionMax().x - w - 4.0f));
            muted(right);
            ImGui::PopID();
        }
    }
    clipper.End();
    ImGui::EndChild();
}

// ---- the inspector frame -------------------------------------------------------------------------------------------

void InspectWorkspace::drawInspector() {
    const Subject& subject = store_->workspace.project.subject;
    switch (subject.kind) {
    case Subject::Kind::None:
    case Subject::Kind::Scene: drawNodeInspector(subject.ref); break;
    case Subject::Kind::Asset: drawAssetDetail(subject.id); break;
    case Subject::Kind::Stem: drawStemDetail(subject.id); break;
    case Subject::Kind::Element:
        if (subject.element == "environment" || subject.element == "camera") {
            drawNodeInspector(subject.ref);
            break;
        }
        heading(subject.id.empty() ? subject.element : subject.id);
        muted(subject.element);
        sectionGap();
        muted("An element of the flattened scene. Its parameters are in the World panel's Inspector (Advanced).",
              true);
        break;
    case Subject::Kind::Result:
        muted("A result: shown in Create.", true);
        break;
    }
    if (!status_.empty()) {
        sectionGap();
        muted(status_, true);
    }
}

// Ask the art agent, Reveal and Copy id. `file` is the file on disk (empty: none); `reference` is what the art agent is told.
void InspectWorkspace::drawHandoffs(const std::string& id, const std::string& file, const std::string& reference) {
    sectionGap();
    const session::Gate ask = host.askArtAgent ? session::Gate::ok()
                                               : session::Gate{session::GateState::Disabled, "No assistant in this session", {}};
    if (kit::gatedButton("Ask the art agent", ask) && host.askArtAgent) {
        host.askArtAgent(reference);
    }
    const session::Gate reveal = file.empty() ? session::Gate{session::GateState::Disabled, "No file on disk", {}}
                                              : session::Gate::ok();
    if (kit::gatedButton("Reveal file", reveal) && host.reveal) {
        host.reveal(file);
        status_ = "Revealed " + file;
    }
    ImGui::SameLine();
    if (ImGui::Button("Copy id") && host.copy) {
        host.copy(id);
        status_ = "Copied " + id;
    }
}

// The scene subject's inspector: the editable one (name, kind, About, the sections, the light and camera controls), then
// the hand-offs. Without an editor (a host that cannot write) it is the read-only facts.
void InspectWorkspace::drawNodeInspector(const SelectionRef& ref) {
    const Subject& subject = store_->workspace.project.subject;
    if (editor != nullptr) {
        editor->drawInspector([this, ref] { drawAbout(ref); });
    } else if (subject.kind == Subject::Kind::Scene) {
        heading(ref.name);
        drawAbout(ref);
    }
    if (subject.kind != Subject::Kind::Scene) {
        return;
    }
    std::string file;
    std::string reference = "node '" + ref.name + "'";
    if (ref.kind == SelectionRef::Kind::Light) {
        reference = "light '" + ref.name + "'";
    } else if (ref.kind == SelectionRef::Kind::Camera) {
        reference = "camera '" + ref.name + "'";
    } else if (const auto& facts = model_.nodeFacts(); facts && facts->name == ref.name && !facts->asset.empty()) {
        const auto& a = model_.nodeAsset();
        file = a ? a->path : std::string{};
        reference += " (asset " + (a ? a->id : facts->asset) + ")";
    }
    drawHandoffs(ref.name, file, reference);
}

// About: what Inspect knows of the selection that the rows do not say (kind, parent, facts, asset, materials, what drives
// it, where it is in the frame).
void InspectWorkspace::drawAbout(const SelectionRef& ref) {
    const studio::ProjectWorkspaceState& state = store_->workspace.project;
    if (state.subject.kind == Subject::Kind::Element) {
        return; // the environment and the film's camera: their rows are the whole story
    }
    if (ref.kind == SelectionRef::Kind::Light) {
        for (const InspectModel::LightRow& l : model_.lights()) {
            if (l.name == ref.name) {
                fact("type", l.type);
            }
        }
        return;
    }
    if (ref.kind == SelectionRef::Kind::Camera) {
        return; // Look through lives in the camera's own section above
    }
    const OutlineTree& tree = model_.tree();
    const auto index = tree.find(ref.name);
    if (index) {
        const NodeRow& n = tree.node(*index);
        fact("kind", n.kind);
        if (const std::string crumb = tree.breadcrumb(*index); !crumb.empty()) {
            fact("in", crumb);
        }
        if (!n.visible) {
            muted("hidden");
        }
    }
    const auto& facts = model_.nodeFacts();
    if (!facts) {
        if (const auto& e = model_.nodeError()) {
            kit::errorBlock(ai::toolErrorCodeName(e->code), e->message, e->recovery);
        } else {
            muted("Reading...");
        }
        return;
    }
    if (facts->position) fact("position", vectorText(*facts->position));
    if (facts->rotationDegrees) fact("rotation", vectorText(*facts->rotationDegrees) + " deg");
    if (facts->scale) fact("scale", vectorText(*facts->scale));
    if (facts->emissiveBoost) fact("emissive boost", fmt::format("{:.2f}", *facts->emissiveBoost));
    if (facts->roughnessScale) fact("roughness scale", fmt::format("{:.2f}", *facts->roughnessScale));
    if (facts->materialParts) fact("material parts", std::to_string(*facts->materialParts));
    fact("parameters", std::to_string(facts->parameterCount));
    if (!facts->asset.empty()) {
        const auto& a = model_.nodeAsset();
        const std::string assetId = a ? a->id : facts->asset;
        muted("asset");
        ImGui::SameLine(150.0f);
        const std::string shown = a && !a->name.empty() ? a->name : facts->asset;
        if (ImGui::SmallButton((shown + "  " + kit::icon::kExternal).c_str())) {
            store_->inspect(Subject{Subject::Kind::Asset, {}, assetId, {}});
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s\nOpen the asset's detail (nothing is loaded)", a ? a->path.c_str() : facts->asset.c_str());
        }
        if (a && !a->hasManifest) {
            ImGui::SameLine();
            muted(a->source == "project" ? "(no import record)" : "(external: no import record)");
        }
    }
    // Materials (parameters, not glTF materials) and what drives the node.
    if (const auto& m = model_.materials()) {
        if (ImGui::TreeNodeEx(fmt::format("Materials ({})###materials", m->matched).c_str())) {
            for (const MaterialRow& row : m->rows) {
                fact(row.path, row.value);
            }
            if (m->matched > m->rows.size()) {
                muted(fmt::format("{} more", m->matched - m->rows.size()));
            }
            ImGui::TreePop();
        }
    }
    if (model_.drivenByKnown()) {
        const auto& routes = model_.drivenBy();
        if (ImGui::TreeNodeEx(fmt::format("Driven by ({})###driven", routes.size()).c_str(),
                              routes.empty() ? ImGuiTreeNodeFlags_Leaf : ImGuiTreeNodeFlags_None)) {
            for (const DrivenBy& d : routes) {
                const std::string line = fmt::format("{} -> {}  ({} {:.2f}){}{}", d.source,
                                                     d.target.substr(std::min(d.target.size(), ref.name.size() + 7)),
                                                     d.op, d.amount, d.bound ? "" : "  unbound", d.enabled ? "" : "  off");
                ImGui::TextUnformatted(line.c_str());
            }
            if (routes.empty()) {
                muted("Nothing modulates this node.");
            }
            ImGui::TreePop();
        }
    }
    // Where in frame? One render.probe, on request.
    const bool asking = model_.probePending();
    ImGui::BeginDisabled(asking);
    if (ImGui::Button(asking ? "Looking..." : "Where in frame?")) {
        const auto px = host.canvasPixels ? host.canvasPixels() : std::pair<int, int>{0, 0};
        model_.requestProbe(ref.name, px.first, px.second);
    }
    ImGui::EndDisabled();
    if (model_.probeNode() == ref.name) {
        if (const auto& p = model_.probe()) {
            if (p->onScreen) {
                muted(fmt::format("In frame, {:.0f}%..{:.0f}% across, {:.0f}%..{:.0f}% down; fills {:.0f}% of the "
                                  "height (from {}). Outlined in the viewport.",
                                  p->left * 100.0f, p->right * 100.0f, p->top * 100.0f, p->bottom * 100.0f,
                                  p->heightFraction * 100.0f, p->rectangleFrom),
                      true);
            } else {
                muted("Not in frame: " + (p->why.empty() ? std::string("outside the frame") : p->why), true);
            }
        } else if (!model_.probeError().empty()) {
            muted(model_.probeError(), true);
        }
    }
}

void InspectWorkspace::drawAssetDetail(const std::string& id) {
    const auto& d = model_.assetDetail();
    if (!d) {
        if (const auto& e = model_.assetDetailError()) {
            if (e->code == ai::ToolErrorCode::NotFound) {
                heading("Missing on disk");
                muted(id, true);
            } else {
                kit::errorBlock(ai::toolErrorCodeName(e->code), e->message, e->recovery);
            }
        } else {
            muted("Reading " + id + "...", true);
        }
        return;
    }
    heading(d->name.empty() ? d->id : d->name);
    ImGui::SameLine();
    (void)kit::chip("asset-kind", d->type.empty() ? "asset" : d->type, 0, palette().textMuted);
    sectionGap();
    for (const DetailLine& line : assetDetailLines(*d)) {
        if (line.notInBuild) {
            notInBuild(line.label);
        } else {
            fact(line.label, line.value);
        }
    }
    // Used by: the gated fallback (one scene document read per scene revision, while this is open, never in a show).
    sectionGap();
    const InspectModel::UsedBy& users = model_.usedBy();
    if (users.heldForShow) {
        heading("Used by");
        muted("Not read while a show is running.", true);
    } else if (!users.known) {
        heading("Used by");
        muted(users.error.empty() ? std::string("Reading the scene...") : users.error, true);
    } else {
        heading(fmt::format("Used by {} node{}", withCommas(users.nodes.size()), users.nodes.size() == 1 ? "" : "s"));
        if (!users.nodes.empty()) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Select all users")) {
                std::vector<SelectionRef> refs;
                refs.reserve(users.nodes.size());
                for (const std::string& n : users.nodes) {
                    refs.push_back({SelectionRef::Kind::Node, n});
                }
                store_->select(std::move(refs));
                // The subject follows the selection; keep the asset open, as the person was looking at it.
                store_->inspect(Subject{Subject::Kind::Asset, {}, id, {}});
                status_ = fmt::format("Selected {} users", users.nodes.size());
            }
        }
        const float rowH = ImGui::GetTextLineHeightWithSpacing();
        if (ImGui::BeginChild("##users", ImVec2(0.0f, std::min(rowH * 10.0f, rowH * static_cast<float>(users.nodes.size()) + 4.0f)),
                              ImGuiChildFlags_Borders)) {
            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(users.nodes.size()), rowH);
            while (clipper.Step()) {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    const std::string& n = users.nodes[static_cast<std::size_t>(i)];
                    const SelectionRef ref{SelectionRef::Kind::Node, n};
                    if (ImGui::Selectable(n.c_str(), store_->workspace.project.selection.contains(ref))) {
                        store_->select({ref}); // and the inspector follows it
                        if (host.frame) {
                            host.frame(false);
                        }
                    }
                }
            }
        }
        ImGui::EndChild();
    }
    std::string reference = "asset " + d->id;
    if (!d->sourceFile.empty()) {
        reference += " (made with " + d->sourceTool + " from " + d->sourceFile + ")";
    }
    if (users.known && !users.nodes.empty()) {
        reference += fmt::format(", used by {} node(s)", users.nodes.size());
    }
    drawHandoffs(d->id, d->path, reference);
}

void InspectWorkspace::drawStemDetail(const std::string& key) {
    for (const StemFacts& s : model_.stems()) {
        if (s.key != key) {
            continue;
        }
        heading(s.label.empty() ? s.key : s.label);
        muted("stem " + s.key);
        sectionGap();
        fact("role", s.role);
        fact("file", s.path);
        fact("duration", fmt::format("{:.2f} s", s.durationSeconds));
        fact("format", fmt::format("{} Hz, {} ch", s.sampleRate, s.channels));
        fact("peak", fmt::format("{:.3f}{}", s.peak, s.silent ? "  (silent)" : ""));
        fact("offset", fmt::format("{:.3f} s", s.offsetSeconds));
        fact("gain", fmt::format("{:.1f} dB", s.gainDb));
        fact("signals", std::to_string(s.signalCount));
        for (const std::string& d : s.diagnostics) {
            muted(d, true);
        }
        drawHandoffs(s.key, s.path, "stem " + s.key);
        return;
    }
    muted("This stem is no longer in the project.");
}

// ---- assets --------------------------------------------------------------------------------------------------------

void InspectWorkspace::drawAssets() {
    if (!store_->session.projectOpen()) {
        kit::emptyState(kit::icon::kFolderOpen, "No project open", "Open a project to see its assets.");
        return;
    }
    ImGui::SetNextItemWidth(220.0f);
    if (ImGui::InputTextWithHint("##asset-search", "Search assets", assetSearch_, sizeof(assetSearch_))) {
        model_.setAssetQuery(assetSearch_, Clock::now());
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(130.0f);
    if (ImGui::BeginCombo("##asset-kind", assetKind_.empty() ? "every kind" : assetKind_.c_str())) {
        for (const char* k : {"", "model", "environment", "texture", "audio", "scene", "reference"}) {
            if (ImGui::Selectable(*k ? k : "every kind", assetKind_ == k)) {
                assetKind_ = k;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(model_.assetsPending());
    if (ImGui::Button("Refresh")) {
        model_.refreshAssets();
    }
    ImGui::EndDisabled();
    const AssetList& list = model_.assets();
    std::vector<const AssetRow*> rows;
    for (const AssetRow& r : list.rows) {
        rows.push_back(&r);
    }
    if (!assetKind_.empty()) {
        std::erase_if(rows, [&](const AssetRow* r) { return r->type != assetKind_; });
    }
    // The project's references/ folder: files the person attached in Create, a group of their own under the assets.
    std::vector<AssetRow> references;
    if (assetKind_.empty() || assetKind_ == "reference") {
        references = filterReferences(model_.references(), assetSearch_);
    }
    // The project's song: by name, in use or set aside by a live input. It is in audio/, not assets/, so the listing may
    // or may not reach it: a row that is the song says when it is set aside; otherwise the song gets a row of its own.
    const edit::MainTrack& track = model_.mainTrack();
    std::string song = track.hasAudio ? track.file : track.setAside;
    const std::string search = assetSearch_;
    const bool searched = std::search(song.begin(), song.end(), search.begin(), search.end(), [](char a, char b) {
                              return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
                          }) != song.end() || search.empty();
    const auto isSong = [&](const AssetRow& r) {
        const std::string name = track.hasAudio ? track.file : track.setAside;
        return !name.empty() && r.type == "audio" && std::filesystem::path(r.path).filename().string() == name;
    };
    if ((!assetKind_.empty() && assetKind_ != "audio") || !searched ||
        std::any_of(rows.begin(), rows.end(), [&](const AssetRow* r) { return isSong(*r); })) {
        song.clear();
    }
    ImGui::SameLine();
    muted(model_.assetsKnown()
              ? assetCountLabel(rows.size(), list.rows.size(), InspectModel::kAssetLimit, !model_.assetsFor().empty())
              : std::string("Listing..."));
    if (!model_.assetsError().empty()) {
        kit::errorBlock("", model_.assetsError(), "");
        return;
    }
    if (model_.assetsKnown() && rows.empty() && references.empty() && song.empty()) {
        if (model_.assetQuery().empty()) {
            kit::emptyState(kit::icon::kFolderOpen, "No assets in this project yet",
                            "Ask the art agent in Create to add some.");
        } else {
            muted("Nothing matches.");
        }
        return;
    }
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable |
                                  ImGuiTableFlags_BordersInnerV;
    if (!ImGui::BeginTable("##assets", 5, flags)) {
        return;
    }
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 2.0f);
    ImGui::TableSetupColumn("Kind", ImGuiTableColumnFlags_WidthFixed, 90.0f);
    ImGui::TableSetupColumn("Ownership", ImGuiTableColumnFlags_WidthFixed, 90.0f);
    ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 120.0f);
    ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, 120.0f);
    ImGui::TableHeadersRow();
    const Subject& subject = store_->workspace.project.subject;
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(rows.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const AssetRow& r = *rows[static_cast<std::size_t>(i)];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            const bool open = subject.kind == Subject::Kind::Asset && subject.id == r.id;
            // A click opens the detail. It never loads anything (A3 OQ-1).
            if (ImGui::Selectable((r.name + "##" + r.id).c_str(), open, ImGuiSelectableFlags_SpanAllColumns)) {
                store_->inspect(Subject{Subject::Kind::Asset, {}, r.id, {}});
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s", r.path.c_str());
            }
            ImGui::TableNextColumn();
            muted(r.type);
            ImGui::TableNextColumn();
            muted(r.scope ? *r.scope : r.source);
            ImGui::TableNextColumn();
            if (r.bytes) {
                ImGui::TextUnformatted(byteSize(*r.bytes).c_str());
            } else {
                ImGui::PushStyleColor(ImGuiCol_Text, palette().textDisabled);
                ImGui::TextUnformatted("not available");
                ImGui::PopStyleColor();
            }
            ImGui::TableNextColumn();
            if (!track.hasAudio && isSong(r)) {
                ImGui::TextUnformatted("not in use");
            } else if (r.present) {
                ImGui::TextUnformatted(*r.present ? "present" : "missing");
            } else {
                ImGui::PushStyleColor(ImGuiCol_Text, palette().textDisabled);
                ImGui::TextUnformatted("not available");
                ImGui::PopStyleColor();
            }
        }
    }
    if (!song.empty()) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        muted("Main track");
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(song.c_str());
        ImGui::TableNextColumn();
        muted("audio");
        ImGui::TableNextColumn();
        muted("project");
        ImGui::TableNextColumn();
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(track.hasAudio ? "in use" : "not in use");
    }
    if (!references.empty()) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        muted(fmt::format("References ({})", references.size()));
        for (const AssetRow& r : references) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            // A click picks the row; a double-click shows the file in the folder (there is no detail for these).
            if (ImGui::Selectable((r.name + "##ref-" + r.id).c_str(), selectedReference_ == r.id,
                                  ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick)) {
                selectedReference_ = r.id;
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && host.reveal) {
                    host.reveal(r.path);
                }
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s", r.path.c_str());
            }
            ImGui::TableNextColumn();
            muted(r.type);
            ImGui::TableNextColumn();
            muted(r.source);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(r.bytes ? byteSize(*r.bytes).c_str() : "not available");
            ImGui::TableNextColumn();
            ImGui::TextUnformatted("present");
        }
    }
    ImGui::EndTable();
}

// ---- stems ---------------------------------------------------------------------------------------------------------

std::optional<double> InspectWorkspace::stemMeter(const std::string& key, double gainDb) {
    // What is heard from this stem now: its loudness through its gain while the transport plays; nothing otherwise.
    const auto& levels = model_.stemLevels();
    const auto it = levels.find(key);
    double& shown = meters_[key];
    shown = advanceMeter(shown, it != levels.end() ? meterFromRms(it->second, gainDb) : 0.0,
                         static_cast<double>(ImGui::GetIO().DeltaTime), host.transportPlaying && host.transportPlaying());
    if (it == levels.end()) {
        return std::nullopt;
    }
    return shown;
}

// ---- layers --------------------------------------------------------------------------------------------------------

// Turns scene elements off to see the rest, for looking only: the Draft view's `hidden` list (view.set_mode). Session
// state: it is never written to the project and never in the undo history. Only what the open scene has is listed.
void InspectWorkspace::drawLayers() {
    if (!store_->session.projectOpen() || draft == nullptr) {
        kit::emptyState(kit::icon::kInspect, "No project", "Open a project to see its layers.");
        return;
    }
    const ui::draft::Report& report = draft->model().report();
    const std::vector<ui::draft::Layer> layers = ui::draft::layerList(report);
    if (!report.known) {
        muted("Reading the scene...");
        return;
    }
    if (layers.empty()) {
        muted("Nothing in this scene can be turned off.", true);
        return;
    }
    const session::Gate gate = store_->availability.gate(session::tool::view_set_mode);
    bool anyOff = false;
    for (const ui::draft::Layer& layer : layers) {
        anyOff = anyOff || !layer.on;
        bool on = layer.on;
        ImGui::PushID(layer.feature.c_str());
        ImGui::BeginDisabled(!gate.enabled());
        if (ImGui::Checkbox(layer.label.c_str(), &on)) {
            draft->model().setLayerHidden(layer.feature, !on);
        }
        ImGui::EndDisabled();
        if (!gate.enabled() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            kit::gateTooltip(gate);
        }
        ImGui::PopID();
    }
    ImGui::Dummy(ImVec2(0.0f, 4.0f));
    ImGui::BeginDisabled(!anyOff || !gate.enabled());
    if (ImGui::Button("Show all") ) {
        draft->model().showAllLayers();
    }
    ImGui::EndDisabled();
    if (!draft->model().switchNote().empty()) {
        muted(draft->model().switchNote(), true);
    }
}

} // namespace avgen::ui::inspect
