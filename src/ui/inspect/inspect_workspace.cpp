#include "ui/inspect/inspect_workspace.hpp"

#include "core/log.hpp"
#include "ui/inspect/selection_logic.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/kit_logic.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/menu.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/call_once.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/theme.hpp"
#include "ui/kit/controls.hpp"
#include "ui/style.hpp"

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

// "model", as a word that starts a line.
std::string capital(std::string text) {
    if (!text.empty()) {
        text[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(text[0])));
    }
    return text;
}

// A fact row: the label muted, the value beside it, wrapped.
void fact(std::string_view label, std::string_view value, kit::Tone tone = kit::Tone::Plain) {
    const std::string shown = capital(std::string(label));
    muted(shown);
    ImGui::SameLine(std::max(kit::metrics().fieldLabel + 8.0f, ImGui::CalcTextSize(shown.c_str()).x + 12.0f));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::PushStyleColor(ImGuiCol_Text, kit::toneColour(tone));
    ImGui::TextUnformatted(value.data(), value.data() + value.size());
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
}

// A section's heading in the outline: a card with its name and how many it holds. `open` null: it does not open. The last
// item is the heading, so a menu can hang on it. True when it was pressed.
bool outlineHead(const char* label, std::size_t count, bool* open, bool chosen = false) {
    const Palette& p = palette();
    const kit::Metrics& m = kit::metrics();
    const float height = 30.0f;
    ImGui::Dummy(ImVec2(0.0f, 1.0f));
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const ImVec2 end(at.x + std::max(40.0f, ImGui::GetContentRegionAvail().x), at.y + height);
    const bool pressed = ImGui::InvisibleButton(label, ImVec2(end.x - at.x, height), ImGuiButtonFlags_EnableNav);
    const ImGuiLastItemData item = GImGui->LastItemData;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(at, end, chosen ? p.selected : ImGui::IsItemHovered() ? p.raised : p.card, m.radiusCard);
    dl->AddRect(at, end, p.line, m.radiusCard);
    ImGui::RenderNavCursor(ImRect(at, end), ImGui::GetItemID());
    const float midY = at.y + height * 0.5f;
    if (open != nullptr) {
        if (pressed) {
            *open = !*open;
        }
        kit::markAt(dl, ImVec2(at.x + 17.0f, midY), *open ? kit::icon::kChevronDown : kit::icon::kChevronRight, p.textMuted);
    }
    const std::string_view words(label, ImGui::FindRenderedTextEnd(label));
    float x = at.x + 32.0f;
    {
        kit::StrongScope strong;
        kit::textAt(dl, x, midY, words, p.text);
        x += ImGui::CalcTextSize(words.data(), words.data() + words.size()).x + 8.0f;
    }
    if (open != nullptr) {
        kit::textAt(dl, x, midY, withCommas(count), p.textMuted);
    }
    GImGui->LastItemData = item;
    return pressed;
}

struct OutlineLine {
    std::string name;
    std::string detail; // at the right end, muted
    const char* icon = kit::icon::kBox;
    bool chosen = false;
    bool faint = false; // hidden, or only to read
    bool can = true;    // can be pressed
    bool first = false; // no line above it
    float indent = 0.0f;
    const bool* open = nullptr; // it holds others: a chevron, shown open or not
};
// One line under a heading. `id` names its item, which is the last one after it. Pressed: the line; Opened: its chevron.
enum class LineHit : std::uint8_t { None, Pressed, Opened };
LineHit outlineLine(const char* id, const OutlineLine& line) {
    const Palette& p = palette();
    const kit::Metrics& m = kit::metrics();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float width = std::max(40.0f, ImGui::GetContentRegionAvail().x);
    const float height = m.listRow;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    LineHit out = LineHit::None;
    if (!line.first) {
        dl->AddLine(at, ImVec2(at.x + width, at.y), p.line);
    }
    float x = at.x + line.indent;
    const float chevron = line.open != nullptr ? 18.0f : 0.0f;
    bool overChevron = false;
    if (line.open != nullptr) {
        ImGui::SetCursorScreenPos(ImVec2(x - 2.0f, at.y));
        if (ImGui::InvisibleButton("##open", ImVec2(chevron + 2.0f, height))) {
            out = LineHit::Opened;
        }
        overChevron = ImGui::IsItemHovered();
    }
    const float start = line.open != nullptr ? x + chevron : at.x;
    ImGui::SetCursorScreenPos(ImVec2(start, at.y));
    ImGui::BeginDisabled(!line.can);
    if (ImGui::InvisibleButton(id, ImVec2(std::max(10.0f, at.x + width - start), height), ImGuiButtonFlags_EnableNav)) {
        out = LineHit::Pressed;
    }
    ImGui::EndDisabled();
    const ImGuiLastItemData item = GImGui->LastItemData;
    const bool hot = line.can && ImGui::IsItemHovered();
    if (line.chosen || hot) {
        dl->AddRectFilled(ImVec2(at.x - 6.0f, at.y + 1.0f), ImVec2(at.x + width + 6.0f, at.y + height), line.chosen ? p.selected : p.raised, m.radiusMark);
    }
    ImGui::RenderNavCursor(ImRect(ImVec2(start, at.y), ImVec2(at.x + width, at.y + height)), ImGui::GetItemID());
    const float midY = at.y + height * 0.5f;
    if (line.open != nullptr) {
        kit::markAt(dl, ImVec2(x + 7.0f, midY), *line.open ? kit::icon::kChevronDown : kit::icon::kChevronRight, overChevron ? p.text : p.textMuted);
        x += chevron;
    }
    const ImU32 quiet = line.faint && !line.chosen ? p.textDisabled : p.textMuted;
    kit::markAt(dl, ImVec2(x + 8.0f, midY), line.icon, quiet);
    x += 24.0f;
    const auto wide = [](std::string_view s) { return ImGui::CalcTextSize(s.data(), s.data() + s.size()).x; };
    float right = at.x + width;
    if (!line.detail.empty() && right - x > 90.0f) {
        const std::string shown = kit::ellipsize(line.detail, (right - x) * 0.55f, wide);
        right -= wide(shown);
        kit::textAt(dl, right, midY, shown, quiet);
        right -= 8.0f;
    }
    const std::string shown = kit::ellipsize(line.name, std::max(1.0f, right - x), wide);
    kit::textAt(dl, x, midY, shown, !line.faint ? p.text : line.chosen ? p.textMuted : p.textDisabled); // on the chosen colour the faintest grey cannot be read
    if (shown != line.name && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        ui::tooltip("%s", line.name.c_str());
    }
    ImGui::SetCursorScreenPos(at);
    ImGui::Dummy(ImVec2(width, height - ImGui::GetStyle().ItemSpacing.y));
    GImGui->LastItemData = item;
    return out;
}

bool beginRegion(const char* name, bool* visible, ImGuiDockNodeFlags extra = 0, ImGuiWindowFlags flags = 0) {
    ImGuiWindowClass cls;
    cls.DockNodeFlagsOverrideSet = ImGuiDockNodeFlags_NoWindowMenuButton | extra;
    ImGui::SetNextWindowClass(&cls);
    const bool open = ImGui::Begin(name, nullptr, ImGuiWindowFlags_NoCollapse | flags);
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

// The mark before something's name, by what it is.
const char* kindIcon(std::string_view kind) {
    if (kind == "audio" || kind == "song") {
        return kit::icon::kMusic;
    }
    if (kind == "texture" || kind == "environment") {
        return kit::icon::kImage;
    }
    if (kind == "group") {
        return kit::icon::kLayers;
    }
    return kind == "reference" || kind == "file" ? kit::icon::kFile : kit::icon::kBox;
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
    ImGui::DockBuilderSplitNode(centre, ImGuiDir_Right, 0.30f, &right, &centre);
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
    if (beginRegion(kTransportWindow, &shown, ImGuiDockNodeFlags_NoTabBar | ImGuiDockNodeFlags_NoResize,
                    ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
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
                          palette().accent, ("In frame: " + primary.name).c_str());
        }
    }
    // The toolbar: the viewpoint menu (Editor / Film / Through), frame selection and frame all. Studio-owned: no
    // Session call, never camera.set.
    // D2: a "Render this view" still goes under the toolbar; the toolbar and the badges draw over it.
    const bool onStill = draft != nullptr && draft->drawStill(image);
    const float top = image.y + 8.0f;
    const float gap = 8.0f;
    const std::vector<scene::CameraRig> rigs = host.rigs ? host.rigs() : std::vector<scene::CameraRig>{};
    const scene::ViewportView v = host.view ? host.view() : scene::ViewportView{};
    const bool forced = host.viewForced && host.viewForced();
    const auto look = [](const char* icon, const char* tip, bool on = false) {
        return kit::ButtonLook{.kind = kit::ButtonKind::Quiet, .size = kit::ButtonSize::View, .icon = icon, .tooltip = tip, .wordless = true, .on = on};
    };
    // The groups after the first one keep their width, so the first gives way; Render this view loses its words before the
    // first is down to nothing.
    const bool words = draft != nullptr && image.width - 16.0f - toolbarRest_ >= 110.0f;
    const float renderWords = draft != nullptr ? ui::draft::DraftControls::renderWords() : 0.0f;
    const float rest = toolbarRest_ - (words ? 0.0f : renderWords);
    const kit::ButtonLook view{.kind = kit::ButtonKind::Quiet, .size = kit::ButtonSize::View, .after = kit::icon::kChevronDown,
                               .tooltip = "What the viewport shows. Looking around never moves the film's camera"};
    const float chrome = kit::buttonSize("###x", view).x + 8.0f;
    bool menu = false;
    ImVec2 at(image.x + 8.0f, top);
    {
        kit::Over over(at);
        const std::string shown = fitViewLabel(viewLabel(v, rigs, forced), image.width - 16.0f - rest - chrome);
        menu = kit::button((shown + "###inspect-view").c_str(), view);
        at.x = over.end().x;
    }
    const float viewRight = at.x;
    if (menu) {
        ImGui::OpenPopup("inspect-viewpoint");
    }
    ImGui::SetNextWindowPos(ImVec2(image.x + 8.0f, top + kit::overHeight() + 4.0f), ImGuiCond_Appearing);
    if (const kit::MenuLook menuLook; ImGui::BeginPopup("inspect-viewpoint")) {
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
        at.x = draft->drawToolbar(ImVec2(at.x + gap, top), words).x; // Full, Draft and Render this view
    }
    // The gizmo's mode. Rotate has no key here (E is fly-up while the pointer is over the picture), so it is a button.
    if (ui::GizmoMode* mode = host.gizmoMode ? host.gizmoMode() : nullptr; mode != nullptr) {
        kit::Over over(ImVec2(at.x + gap, top));
        if (kit::button("Move##gizmo", look(kit::icon::kMove, "Move", *mode == ui::GizmoMode::Move))) {
            *mode = ui::GizmoMode::Move;
        }
        ImGui::SameLine(0.0f, 2.0f);
        if (kit::button("Rotate##gizmo", look(kit::icon::kTurn, "Rotate", *mode == ui::GizmoMode::Rotate))) {
            *mode = ui::GizmoMode::Rotate;
        }
        ImGui::SameLine(0.0f, 2.0f);
        if (kit::button("Scale##gizmo", look(kit::icon::kScale, "Scale", *mode == ui::GizmoMode::Scale))) {
            *mode = ui::GizmoMode::Scale;
        }
        at.x = over.end().x;
    }
    {
        kit::Over over(ImVec2(at.x + gap, top));
        const session::Gate any = store_->workspace.project.selection.empty()
                                      ? session::Gate{session::GateState::Disabled, "Nothing is selected", {}}
                                      : session::Gate::ok();
        if (kit::button("Frame", look(kit::icon::kFrame, "Frame the selection (F)"), any) && host.frame) {
            host.frame(false);
        }
        ImGui::SameLine(0.0f, 2.0f);
        if (kit::button("Frame all", look(kit::icon::kFill, "Frame everything (Shift+F)")) && host.frame) {
            host.frame(true);
        }
        at.x = over.end().x;
    }
    // The clean view and the movement keys, at the right edge.
    bool* clean = host.cleanView ? host.cleanView() : nullptr;
    {
        const kit::ButtonLook keys = look(kit::icon::kKeyboard, "The keys, along the bottom", tipShown_);
        const float width = 8.0f + kit::buttonSize("Keys", keys).x * (clean != nullptr ? 2.0f : 1.0f) + (clean != nullptr ? 2.0f : 0.0f);
        const float x = std::max(at.x + gap, image.x + image.width - 8.0f - width);
        kit::Over over(ImVec2(x, top));
        if (clean != nullptr) {
            if (kit::button("Clean", look(kit::icon::kHidden, "Clean view: no helpers, and nothing is selected (H)", *clean))) {
                *clean = !*clean;
            }
            ImGui::SameLine(0.0f, 2.0f);
        }
        if (kit::button("Keys", keys)) {
            tipShown_ = !tipShown_;
        }
        (void)over.end();
        toolbarRest_ = at.x + gap + width - viewRight + (words ? 0.0f : renderWords);
    }
    // The movement keys along the bottom edge, wrapped to the viewport's width; the close mark puts it away (Keys brings it back).
    bool onTip = false;
    if (tipShown_) {
        struct Key {
            const char* key;
            const char* does;
        };
        static constexpr std::array<Key, 11> kKeys{{{"WASD", "Fly"}, {"Q E", "Down, up"}, {"Drag", "Look"}, {"Scroll", "Zoom"},
                                                    {"Shift Alt", "Speed"}, {"Arrows", "Nudge"}, {"1 to 4", "Tools"}, {"F", "Frame"},
                                                    {"H", "Clean"}, {"Cmd click", "Note"}, {"Right click", "Menu"}}};
        const float pad = 12.0f;
        const float between = 16.0f;
        const float line = kit::overHeight();
        const float room = std::max(120.0f, image.width - 16.0f) - 2.0f * pad - 24.0f;
        struct Place {
            float x, y, words;
        };
        std::array<Place, kKeys.size()> places{};
        float x = 0.0f;
        float y = 0.0f;
        float widest = 0.0f;
        for (std::size_t i = 0; i < kKeys.size(); ++i) {
            float keyWidth = 0.0f;
            {
                kit::StrongScope strong;
                keyWidth = ImGui::CalcTextSize(kKeys[i].key).x + 5.0f;
            }
            const float width = keyWidth + ImGui::CalcTextSize(kKeys[i].does).x;
            if (x > 0.0f && x + width > room) {
                x = 0.0f;
                y += 20.0f;
            }
            places[i] = {x, y, keyWidth};
            widest = std::max(widest, x + width);
            x += width + between;
        }
        const ImVec2 a(image.x + 8.0f, image.y + image.height - 8.0f - line - y);
        const ImVec2 b(a.x + widest + 2.0f * pad + 24.0f, a.y + line + y);
        const ui::OverPicture dark;
        const Palette& p = palette();
        ImDrawList* list = ImGui::GetWindowDrawList();
        list->AddRectFilled(a, b, p.bar, kit::metrics().radiusBar);
        for (std::size_t i = 0; i < kKeys.size(); ++i) {
            const float midY = a.y + line * 0.5f + places[i].y;
            {
                kit::StrongScope strong;
                kit::textAt(list, a.x + pad + places[i].x, midY, kKeys[i].key, p.text);
            }
            kit::textAt(list, a.x + pad + places[i].x + places[i].words, midY, kKeys[i].does, p.textMuted);
        }
        ImGui::SetCursorScreenPos(ImVec2(b.x - 28.0f, a.y + (line - kit::metrics().valueAction) * 0.5f));
        if (kit::iconButton("Close##keys-tip", kit::icon::kClose, "Put the keys away", session::Gate::ok(), p.textMuted)) {
            tipShown_ = false;
        }
        onTip = ImGui::IsItemHovered();
    }
    // D2: the badge row, below the toolbar's line.
    const bool onBadges =
        draft != nullptr && draft->drawBadges(image, top + kit::overHeight() + 6.0f);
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
        if (const kit::MenuLook look; ImGui::BeginPopup("inspect-viewport-menu")) {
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
    const OutlineTree& tree = model_.tree();
    const float side = kit::metrics().fieldHeight;
    if (kit::searchBox("##outline-search", "Find an object", search_, sizeof(search_), ImGui::GetContentRegionAvail().x - side - 4.0f)) {
        view_.search = search_;
    }
    ImGui::SameLine(0.0f, 4.0f);
    if (kit::iconButton("Kinds", kit::icon::kSliders, "Show only some kinds", session::Gate::ok(),
                        view_.kinds.empty() ? palette().textMuted : palette().accent, ImVec2(side, side))) {
        ImGui::OpenPopup("outline-kinds");
    }
    if (const kit::MenuLook look; ImGui::BeginPopup("outline-kinds")) {
        ImGui::PushItemFlag(ImGuiItemFlags_AutoClosePopups, false);
        for (const auto& [kind, count] : tree.kindCounts()) {
            if (ImGui::MenuItem((capital(kind) + "###kind-" + kind).c_str(), withCommas(count).c_str(), view_.kinds.contains(kind))) {
                if (!view_.kinds.erase(kind)) {
                    view_.kinds.insert(kind);
                }
            }
        }
        ImGui::PopItemFlag();
        ImGui::Separator();
        if (ImGui::MenuItem("Every kind", nullptr, false, !view_.kinds.empty())) {
            view_.kinds.clear();
        }
        ImGui::EndPopup();
    }

    if (!model_.summaryKnown()) {
        if (const auto& e = model_.summaryError()) {
            if (e->code == ai::ToolErrorCode::Unavailable) {
                muted("This scene has no named objects.", true);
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
        view_.rootsOpen = true; // a selection made elsewhere is revealed
    }
    (void)outlineHead("Objects###objects", tree.size(), &view_.rootsOpen);
    if (view_.rootsOpen || filtering) {
        drawOutlineRows();
    }
    // Lights, cameras, the stems and the environment: the rest of what is in the scene.
    const ui::Selection& selection = store_->workspace.project.selection;
    const auto pick = [&](const SelectionRef& ref) {
        selectFromOutline(*store_, ref, modifierNow());
        if (host.frame) {
            host.frame(false);
        }
    };
    const std::vector<InspectModel::LightRow>& lights = model_.lights();
    (void)outlineHead("Lights###lights", lights.size(), &lightsOpen_);
    if (lightsOpen_) {
        for (std::size_t i = 0; i < lights.size(); ++i) {
            const InspectModel::LightRow& l = lights[i];
            const SelectionRef ref{SelectionRef::Kind::Light, l.name};
            ImGui::PushID(static_cast<int>(i));
            const LineHit hit = outlineLine((l.name + "##light").c_str(),
                                            {.name = l.name, .detail = l.derived ? l.type + ", made by the scene" : l.type, .icon = kit::icon::kLight,
                                             .chosen = !l.derived && selection.contains(ref), .faint = l.derived, .can = !l.derived, .first = i == 0});
            ImGui::PopID();
            if (hit == LineHit::Pressed) {
                pick(ref);
            }
        }
    }
    const std::vector<scene::CameraRig> rigs = host.rigs ? host.rigs() : std::vector<scene::CameraRig>{};
    (void)outlineHead("Cameras###cameras", rigs.size(), &camerasOpen_);
    // G-9: the Cameras panel's survivors. Add a camera where the viewport looks; on a camera, look through it, place it
    // at the viewpoint, delete it. One tool call, one undo entry each.
    if (const kit::MenuLook look; ImGui::BeginPopupContextItem("##cameras.menu")) {
        const session::Gate add = store_->availability.gate(session::tool::camera_add);
        if (ImGui::MenuItem("Add Camera at the Viewpoint", nullptr, false, add.enabled())) {
            addCameraAtViewpoint();
        }
        kit::gateTooltip(add);
        ImGui::EndPopup();
    }
    if (camerasOpen_) {
        for (std::size_t i = 0; i < rigs.size(); ++i) {
            const scene::CameraRig& rig = rigs[i];
            const SelectionRef ref{SelectionRef::Kind::Camera, rig.name};
            const LineHit hit = outlineLine((rig.name + "##camera").c_str(), {.name = rig.name, .detail = rig.id == scene::kMainCamera ? "main" : "",
                                                                              .icon = kit::icon::kCamera, .chosen = selection.contains(ref), .first = i == 0});
            if (const kit::MenuLook look; rig.id != scene::kMainCamera && ImGui::BeginPopupContextItem(("##camera.menu." + rig.name).c_str())) {
                drawRigMenu(rig);
                ImGui::EndPopup();
            }
            if (hit == LineHit::Pressed) {
                pick(ref);
            }
        }
    }
    if (!cameraNote_.empty()) {
        muted(cameraNote_);
    }
    const Subject& subject = store_->workspace.project.subject;
    const std::vector<StemFacts>& stems = model_.stems();
    if (outlineHead("Stems###stems", stems.size(), &stemsOpen_) && stemsOpen_) {
        bottomWanted_ = Bottom::Stems;
    }
    if (stemsOpen_) {
        for (std::size_t i = 0; i < stems.size(); ++i) {
            const StemFacts& s = stems[i];
            if (outlineLine((s.key + "##stem").c_str(), {.name = s.label.empty() ? s.key : s.label, .detail = s.role, .icon = kit::icon::kMusic,
                                                         .chosen = subject.kind == Subject::Kind::Stem && subject.id == s.key, .first = i == 0}) == LineHit::Pressed) {
                store_->inspect(Subject{Subject::Kind::Stem, {}, s.key, {}});
                bottomWanted_ = Bottom::Stems;
            }
        }
    }
    if (outlineHead("Environment##env", 0, nullptr, subject.kind == Subject::Kind::Element && subject.element == "environment")) {
        selectWorld(*store_, WorldSelection{WorldSelection::Kind::Environment, ""});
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
        muted(view_.search.empty() ? std::string("Nothing of that kind.") : fmt::format("Nothing is named \"{}\".", view_.search), true);
        if (!view_.search.empty() && kit::button("Search the assets")) {
            std::snprintf(assetSearch_, sizeof(assetSearch_), "%s", view_.search.c_str());
            model_.setAssetQuery(view_.search, Clock::now());
            bottomWanted_ = Bottom::Assets;
        }
        return;
    }
    if (filtering) {
        muted(fmt::format("{} of {}", withCommas(rows.size()), withCommas(tree.size())));
    }
    const float rowH = kit::metrics().listRow;
    // As tall as its rows, up to 70% of the panel: a short scene must not push Lights, Cameras, Stems and
    // Environment below the fold under an empty box.
    const float fit = std::max(1.0f, static_cast<float>(rows.size())) * rowH;
    const float listH = std::min(fit, std::max(rowH * 4.0f, ImGui::GetContentRegionAvail().y * 0.70f));
    const float out = 6.0f; // the ground of a chosen line goes this far past it
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() - out);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(out, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, 0);
    const bool rowsSeen = ImGui::BeginChild("##outline-rows", ImVec2(ImGui::GetContentRegionAvail().x + out, listH), ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    if (!rowsSeen) {
        ImGui::EndChild();
        return;
    }
    // Scroll a revealed selection into view.
    if (!scrollTo_.empty()) {
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (tree.node(rows[i].node).name == scrollTo_) {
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
            const NodeRow& n = tree.node(r.node);
            const SelectionRef ref{SelectionRef::Kind::Node, n.name};
            std::string label = n.name;
            if (r.childCount > 0) {
                label += fmt::format("  ({})", withCommas(r.childCount));
            }
            // The kind (and, in a search, where it is), at the right end.
            std::string right = n.kind;
            if (filtering) {
                if (const std::string crumb = tree.breadcrumb(r.node); !crumb.empty()) {
                    right = crumb + ", " + right;
                }
            }
            const LineHit hit = outlineLine((label + "##row").c_str(),
                                            {.name = label, .detail = right, .icon = kindIcon(n.kind), .chosen = state.selection.contains(ref),
                                             .faint = !n.visible, .first = i == 0, .indent = static_cast<float>(r.depth) * 16.0f,
                                             .open = r.childCount > 0 ? &r.open : nullptr});
            if (hit == LineHit::Opened) {
                if (r.open) {
                    view_.open.erase(n.name);
                } else {
                    view_.open.insert(n.name);
                }
            } else if (hit == LineHit::Pressed) {
                selectFromOutline(*store_, ref, modifierNow());
                if (host.frame) {
                    host.frame(false); // a click brings it into focus: the camera glides to frame the selection
                }
            }
            if (const kit::MenuLook look; ImGui::BeginPopupContextItem("##row-menu")) {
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
        heading(subject.id.empty() ? capital(subject.element) : subject.id);
        muted("Its values are in Advanced, on the World panel.", true);
        break;
    case Subject::Kind::Result:
        muted("A result is shown in Create.", true);
        break;
    }
    if (!status_.empty()) {
        kit::gap(kit::Gap::Group);
        muted(status_, true);
    }
}

// Ask the art agent, Reveal and Copy id. `file` is the file on disk (empty: none); `reference` is what the art agent is told.
void InspectWorkspace::drawHandoffs(const std::string& id, const std::string& file, const std::string& reference) {
    kit::gap(kit::Gap::Group);
    const session::Gate ask = host.askArtAgent ? session::Gate::ok()
                                               : session::Gate{session::GateState::Disabled, "No assistant in this session", {}};
    if (kit::button("Ask the art agent", {}, ask) && host.askArtAgent) {
        host.askArtAgent(reference);
    }
    const session::Gate reveal = file.empty() ? session::Gate{session::GateState::Disabled, "No file on disk", {}}
                                              : session::Gate::ok();
    kit::gap(kit::Gap::Group);
    if (kit::button("Reveal file", {}, reveal) && host.reveal) {
        host.reveal(file);
        status_ = "Revealed " + file;
    }
    ImGui::SameLine();
    if (kit::button("Copy its name") && host.copy) {
        host.copy(id);
        status_ = "Copied " + id;
    }
}

// The scene subject's inspector: the editable one (name, kind, About, the sections, the light and camera controls), then
// the hand-offs. Without an editor (a host that cannot write) it is the read-only facts.
void InspectWorkspace::drawNodeInspector(const SelectionRef& ref) {
    const Subject& subject = store_->workspace.project.subject;
    const std::function<void()> handoffs = [this, &ref] { drawNodeHandoffs(ref); };
    if (editor != nullptr) {
        editor->drawInspector([this, ref] { drawAbout(ref); }, subject.kind == Subject::Kind::Scene ? handoffs : std::function<void()>{});
    } else if (subject.kind == Subject::Kind::Scene) {
        heading(ref.name);
        drawAbout(ref);
        handoffs();
    }
}

void InspectWorkspace::drawNodeHandoffs(const SelectionRef& ref) {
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
                fact("Kind", l.type);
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
        const std::string shown = a && !a->name.empty() ? a->name : facts->asset;
        (void)kit::fieldRow("Asset");
        if (kit::button((shown + "###asset").c_str(), {.after = kit::icon::kExternal, .tooltip = a ? a->path.c_str() : facts->asset.c_str()})) {
            store_->inspect(Subject{Subject::Kind::Asset, {}, assetId, {}});
        }
    }
    // Materials (parameters, not glTF materials) and what drives the node.
    if (const auto& m = model_.materials()) {
        if (kit::cardPart("materials", "Materials", {.text = std::to_string(m->matched)})) {
            for (const MaterialRow& row : m->rows) {
                fact(row.path, row.value);
            }
            if (m->matched > m->rows.size()) {
                muted(fmt::format("{} more", m->matched - m->rows.size()));
            }
        }
    }
    if (model_.drivenByKnown()) {
        const auto& routes = model_.drivenBy();
        if (kit::cardPart("driven", "Driven by", {.text = std::to_string(routes.size())})) {
            for (const DrivenBy& d : routes) {
                const std::string target = d.target.substr(std::min(d.target.size(), ref.name.size() + 7));
                const std::string line = fmt::format("{} {:.2f}{}{}", d.op, d.amount, d.bound ? "" : ", nothing has this name", d.enabled ? "" : ", off");
                fact(d.source, target + "  " + line, d.bound && d.enabled ? kit::Tone::Plain : kit::Tone::Muted);
            }
            if (routes.empty()) {
                muted("Nothing");
            }
        }
    }
    // Where in frame? One render.probe, on request.
    const bool asking = model_.probePending();
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    if (kit::button(asking ? "Looking...###where" : "Where in frame?###where", {.width = kit::buttonSize("Where in frame?").x},
                    asking ? session::Gate{session::GateState::Disabled, "Looking for it", {}} : session::Gate::ok())) {
        const auto px = host.canvasPixels ? host.canvasPixels() : std::pair<int, int>{0, 0};
        model_.requestProbe(ref.name, px.first, px.second);
    }
    if (model_.probeNode() == ref.name) {
        if (const auto& p = model_.probe()) {
            if (p->onScreen) {
                muted(fmt::format("In frame: {:.0f}% to {:.0f}% across, {:.0f}% to {:.0f}% down, {:.0f}% of the height.",
                                  p->left * 100.0f, p->right * 100.0f, p->top * 100.0f, p->bottom * 100.0f,
                                  p->heightFraction * 100.0f),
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
    muted(d->type.empty() ? "asset" : d->type);
    kit::gap(kit::Gap::Group);
    for (const DetailLine& line : assetDetailLines(*d)) {
        if (line.notInBuild) {
            fact(line.label, "Not known", kit::Tone::Muted);
        } else {
            fact(line.label, line.value);
        }
    }
    // Used by: the gated fallback (one scene document read per scene revision, while this is open, never in a show).
    kit::gap(kit::Gap::Group);
    const InspectModel::UsedBy& users = model_.usedBy();
    if (users.heldForShow) {
        heading("Used by");
        muted("Not read while a show is running.", true);
    } else if (!users.known) {
        heading("Used by");
        muted(users.error.empty() ? std::string("Reading the scene...") : users.error, true);
    } else {
        heading(fmt::format("Used by {} object{}", withCommas(users.nodes.size()), users.nodes.size() == 1 ? "" : "s"));
        if (!users.nodes.empty()) {
            ImGui::SameLine();
            if (kit::button("Select them all")) {
                std::vector<SelectionRef> refs;
                refs.reserve(users.nodes.size());
                for (const std::string& n : users.nodes) {
                    refs.push_back({SelectionRef::Kind::Node, n});
                }
                store_->select(std::move(refs));
                // The subject follows the selection; keep the asset open, as the person was looking at it.
                store_->inspect(Subject{Subject::Kind::Asset, {}, id, {}});
                status_ = fmt::format("Selected {}", users.nodes.size());
            }
        }
        const float rowH = kit::metrics().listRow;
        ImGui::PushStyleColor(ImGuiCol_ChildBg, 0);
        const bool seen = ImGui::BeginChild("##users", ImVec2(0.0f, std::min(rowH * 10.0f, rowH * static_cast<float>(users.nodes.size()))));
        ImGui::PopStyleColor();
        if (seen) {
            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(users.nodes.size()), rowH);
            while (clipper.Step()) {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    const std::string& n = users.nodes[static_cast<std::size_t>(i)];
                    const SelectionRef ref{SelectionRef::Kind::Node, n};
                    if (outlineLine(n.c_str(), {.name = n, .chosen = store_->workspace.project.selection.contains(ref), .first = i == 0}) == LineHit::Pressed) {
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
        ImGui::SameLine();
        muted("stem");
        kit::gap(kit::Gap::Group);
        fact("is the", s.role);
        fact("file", s.path);
        fact("duration", fmt::format("{:.2f} s", s.durationSeconds));
        fact("format", fmt::format("{} Hz, {} ch", s.sampleRate, s.channels));
        fact("peak", fmt::format("{:.3f}{}", s.peak, s.silent ? "  (silent)" : ""));
        fact("moved by", fmt::format("{:.3f} s", s.offsetSeconds));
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
        kit::emptyState(kit::icon::kFolderOpen, "No project", "Open a project to see its assets.");
        return;
    }
    if (kit::searchBox("##asset-search", "Search assets", assetSearch_, sizeof(assetSearch_), std::min(240.0f, ImGui::GetContentRegionAvail().x * 0.4f))) {
        model_.setAssetQuery(assetSearch_, Clock::now());
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(kit::comboWidth({"Every kind", "Environment"}));
    if (kit::beginCombo("##asset-kind", assetKind_.empty() ? std::string("Every kind") : capital(assetKind_))) {
        for (const char* k : {"", "model", "environment", "texture", "audio", "scene", "reference"}) {
            if (ImGui::Selectable(*k ? capital(k).c_str() : "Every kind", assetKind_ == k)) {
                assetKind_ = k;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (kit::iconButton("Refresh", kit::icon::kAgain, "Look again",
                        model_.assetsPending() ? session::Gate{session::GateState::Disabled, "Looking now", {}} : session::Gate::ok(),
                        palette().textMuted, ImVec2(kit::metrics().fieldHeight, kit::metrics().fieldHeight))) {
        model_.refreshAssets();
    }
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
    {
        const std::string count = model_.assetsKnown()
                                      ? assetCountLabel(rows.size(), list.rows.size(), InspectModel::kAssetLimit, !model_.assetsFor().empty())
                                      : std::string("Looking...");
        kit::sameLineRight(ImGui::CalcTextSize(count.c_str()).x);
        kit::row();
        muted(count);
    }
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
    const ImGuiTableFlags flags = ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable | ImGuiTableFlags_NoBordersInBody |
                                  ImGuiTableFlags_NoPadOuterX;
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, 0);
    ImGui::PushStyleColor(ImGuiCol_TableBorderLight, 0); // a column's edge shows when the pointer is on it
    ImGui::PushStyleColor(ImGuiCol_TableBorderStrong, 0);
    const bool table = ImGui::BeginTable("##assets", 5, flags);
    ImGui::PopStyleColor(3);
    if (!table) {
        return;
    }
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 2.0f);
    ImGui::TableSetupColumn("Kind", ImGuiTableColumnFlags_WidthFixed, 110.0f);
    ImGui::TableSetupColumn("Kept in", ImGuiTableColumnFlags_WidthFixed, 110.0f);
    ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 100.0f);
    ImGui::TableSetupColumn("State", ImGuiTableColumnFlags_WidthFixed, 110.0f);
    kit::headersRow();
    const Palette& p = palette();
    const float rowH = kit::metrics().listRow;
    // One row: its name is the item, over the whole of it. `id` names it; nothing to press without one.
    const auto cell = [&](std::string_view text, ImU32 colour) {
        ImGui::TableNextColumn();
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const std::string shown = kit::ellipsize(text, std::max(1.0f, ImGui::GetContentRegionAvail().x),
                                                 [](std::string_view s) { return ImGui::CalcTextSize(s.data(), s.data() + s.size()).x; });
        kit::textAt(ImGui::GetWindowDrawList(), at.x, at.y + rowH * 0.5f - ImGui::GetStyle().CellPadding.y, shown, colour);
        return at;
    };
    const auto assetRow = [&](const std::string& id, const AssetRow& r, bool chosen, std::string_view state, bool missing) {
        ImGui::TableNextRow(0, rowH);
        ImGui::TableNextColumn();
        const float pad = ImGui::GetStyle().CellPadding.y;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float left = at.x;
        const float right = ImGui::GetCurrentTable()->InnerRect.Max.x; // the whole row, not the column
        bool pressed = false;
        ImGui::PushStyleColor(ImGuiCol_Text, 0); // its words are drawn below, on the middle of the row
        pressed = ImGui::Selectable(id.c_str(), chosen, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick,
                                    ImVec2(0.0f, rowH - 2.0f * pad));
        ImGui::PopStyleColor();
        const bool twice = pressed && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
            ui::tooltip("%s", r.path.c_str());
        }
        const float midY = at.y - pad + rowH * 0.5f;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float columnEnd = at.x + ImGui::GetContentRegionAvail().x;
        kit::markAt(dl, ImVec2(at.x + 8.0f, midY), kindIcon(r.type), p.textMuted);
        kit::textAt(dl, at.x + 24.0f, midY,
                    kit::ellipsize(r.name, std::max(1.0f, columnEnd - at.x - 24.0f), [](std::string_view s) { return ImGui::CalcTextSize(s.data(), s.data() + s.size()).x; }), p.text);
        ImGui::TablePushBackgroundChannel();
        dl->AddLine(ImVec2(left, at.y - pad), ImVec2(right, at.y - pad), p.line);
        ImGui::TablePopBackgroundChannel();
        (void)cell(capital(r.type), p.textMuted);
        (void)cell(capital(r.scope ? *r.scope : r.source), p.textMuted);
        (void)cell(r.bytes ? byteSize(*r.bytes) : std::string("Not known"), r.bytes ? p.text : p.textDisabled);
        if (missing) {
            ImGui::TableNextColumn();
            const ImVec2 to = ImGui::GetCursorScreenPos();
            kit::markAt(dl, ImVec2(to.x + 8.0f, midY), kit::icon::kWarning, p.warning);
            kit::textAt(dl, to.x + 22.0f, midY, state, p.warning);
        } else {
            (void)cell(state, state == "Not known" ? p.textDisabled : p.text);
        }
        return twice ? 2 : pressed ? 1 : 0;
    };
    const auto group = [&](const std::string& name) {
        ImGui::TableNextRow(0, rowH);
        (void)cell(name, p.textMuted);
    };
    const Subject& subject = store_->workspace.project.subject;
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(rows.size()), rowH);
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const AssetRow& r = *rows[static_cast<std::size_t>(i)];
            const bool mine = isSong(r);
            const bool missing = r.present && !*r.present;
            const char* state = mine && !missing ? (track.hasAudio ? "In use" : "Not in use") : missing ? "Missing" : r.present ? "Found" : "Not known";
            // A click opens the detail. It never loads anything (A3 OQ-1).
            if (assetRow(r.name + "##" + r.id, r, subject.kind == Subject::Kind::Asset && subject.id == r.id, state, missing) != 0) {
                store_->inspect(Subject{Subject::Kind::Asset, {}, r.id, {}});
            }
        }
    }
    clipper.End();
    if (!song.empty()) {
        AssetRow r;
        r.name = song;
        r.type = "song";
        r.source = "project";
        r.path = "The project's main track";
        (void)assetRow("##main-track", r, false, track.hasAudio ? "In use" : "Not in use", false);
    }
    if (!references.empty()) {
        group("References");
        for (const AssetRow& r : references) {
            // A click picks the row; a double-click shows the file in the folder (there is no detail for these).
            const int hit = assetRow(r.name + "##ref-" + r.id, r, selectedReference_ == r.id, "Found", false);
            if (hit != 0) {
                selectedReference_ = r.id;
            }
            if (hit == 2 && host.reveal) {
                host.reveal(r.path);
            }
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
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(kit::metrics().itemSpacingX, 0.0f));
    for (std::size_t i = 0; i < layers.size(); ++i) {
        const ui::draft::Layer& layer = layers[i];
        anyOff = anyOff || !layer.on;
        bool on = layer.on;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        if (i > 0) {
            ImGui::GetWindowDrawList()->AddLine(at, ImVec2(at.x + width, at.y), palette().line);
        }
        ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + 2.0f));
        ImGui::PushID(layer.feature.c_str());
        ImGui::BeginDisabled(!gate.enabled());
        if (kit::check(layer.label.c_str(), &on)) {
            draft->model().setLayerHidden(layer.feature, !on);
        }
        ImGui::EndDisabled();
        kit::gateTooltip(gate);
        ImGui::PopID();
        ImGui::SetCursorScreenPos(at);
        ImGui::Dummy(ImVec2(width, kit::metrics().listRow));
    }
    ImGui::PopStyleVar();
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    if (kit::button("Show all", {}, !gate.enabled() ? gate : anyOff ? session::Gate::ok() : session::Gate{session::GateState::Disabled, "Every layer is on", {}})) {
        draft->model().showAllLayers();
    }
    if (!draft->model().switchNote().empty()) {
        muted(draft->model().switchNote(), true);
    }
}

} // namespace avgen::ui::inspect
