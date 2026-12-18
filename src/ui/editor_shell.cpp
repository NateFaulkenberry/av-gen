#include "ui/editor_shell.hpp"

#include "core/log.hpp"
#include "ui/kit/kit_logic.hpp"

#include <imgui_internal.h>

#include <algorithm>

namespace avgen::ui {

namespace {

// The centre belongs to the canvas window and to nothing else. The flag has to be repeated when
// the node is rebuilt: DockBuilderAddNode() starts from nothing.
//
// There is deliberately no ImGuiDockNodeFlags_PassthruCentralNode. That flag makes the dockspace's
// host window transparent so a full-window render shows through it, which is the arrangement this
// shell exists to end: the panels around the edge are then chrome painted *over* the world rather
// than beside it, and with the default theme's 94%-opaque window background the world bleeds
// through them.
constexpr ImGuiDockNodeFlags kDockspaceFlags = ImGuiDockNodeFlags_NoDockingOverCentralNode;

} // namespace

ImGuiID beginEditorDockspace() {
    return ImGui::DockSpaceOverViewport(0, nullptr, kDockspaceFlags);
}

bool dockspaceIsEmpty(ImGuiID dockspace) {
    const ImGuiDockNode* node = ImGui::DockBuilderGetNode(dockspace);
    return node == nullptr || (node->IsLeafNode() && node->Windows.Size == 0);
}

void buildDefaultDockLayout(ImGuiID dockspace, EditorLayout& layout) {
    // ADR-2293: the side regions are point widths for the window's size class (kit::regionPlan), not one fraction for
    // every window: 264/304 pt on a laptop, 320/380 pt at 5K, and never less than 720 pt of canvas.
    const ImVec2 work = ImGui::GetMainViewport()->WorkSize;
    const kit::RegionFractions plan = kit::regionFractions(kit::regionPlan(work.x, work.y), work.x, work.y);
    LayoutRatios ratios = defaultLayoutRatios();
    if (plan.left > 0.0f) {
        ratios.left = plan.left;
        ratios.right = plan.right;
        ratios.bottom = plan.bottom;
    }

    ImGui::DockBuilderRemoveNode(dockspace);
    ImGui::DockBuilderAddNode(dockspace, kDockspaceFlags | ImGuiDockNodeFlags_DockSpace);
    // Splits divide the node's current size, so the size has to be right before the first one or
    // the ratios come out of a node that is still zero by zero.
    ImGui::DockBuilderSetNodeSize(dockspace, ImGui::GetMainViewport()->WorkSize);

    ImGuiID centre = dockspace;
    ImGuiID bottom = 0;
    ImGuiID left = 0;
    ImGuiID right = 0;
    // The foot first, then the two columns out of what is left above it. The other order gives a
    // bottom strip that runs the full width *under* the columns, which reads as a third column
    // lying on its side rather than as a transport bar.
    ImGui::DockBuilderSplitNode(centre, ImGuiDir_Down, ratios.bottom, &bottom, &centre);
    ImGui::DockBuilderSplitNode(centre, ImGuiDir_Left, splitRatioWithin(ratios.left, 1.0f), &left, &centre);
    ImGui::DockBuilderSplitNode(centre, ImGuiDir_Right, splitRatioWithin(ratios.right, 1.0f - ratios.left),
                                &right, &centre);

    // The canvas first, so the central node has its occupant before anything else is placed.
    ImGui::DockBuilderDockWindow(kCanvasWindow.data(), centre);
    if (ImGuiDockNode* node = ImGui::DockBuilderGetNode(centre); node != nullptr) {
        // No tab bar over the world, and nothing else may be dropped in beside it. Both are saved
        // with the node, so they survive a restart rather than having to be reapplied each run.
        node->SetLocalFlags(node->LocalFlags | ImGuiDockNodeFlags_NoTabBar |
                            ImGuiDockNodeFlags_NoDockingOverMe);
    }

    for (const EditorPanel& panel : editorPanels()) {
        ImGuiID node = 0;
        switch (panel.region) {
        case DockRegion::Left:
            node = left;
            break;
        case DockRegion::Right:
            node = right;
            break;
        case DockRegion::Bottom:
            node = bottom;
            break;
        case DockRegion::Centre:
        case DockRegion::Floating:
            // Nothing but the canvas is docked into the centre, whatever the registry says. A panel
            // that asked for it floats instead, which is visible and recoverable, where a canvas
            // quietly covered by a panel is neither.
            break;
        }
        if (node != 0) {
            ImGui::DockBuilderDockWindow(panel.id.data(), node);
        }
    }
    // The foot opens on Sequence (ADR-2960) rather than on whichever tab was docked last. This runs only when the
    // layout is built, so a tab the person picks later is saved with the layout and wins.
    if (ImGuiDockNode* foot = ImGui::DockBuilderGetNode(bottom); foot != nullptr) {
        foot->SelectedTabId = ImHashStr("Sequence");
    }
    ImGui::DockBuilderFinish(dockspace);

    layout.setRegionNode(DockRegion::Left, left);
    layout.setRegionNode(DockRegion::Right, right);
    layout.setRegionNode(DockRegion::Bottom, bottom);
    layout.setRegionNode(DockRegion::Centre, centre);
    log::info("editor: default layout rebuilt (left {:.0f}%, right {:.0f}%, foot {:.0f}%)",
              static_cast<double>(ratios.left) * 100.0, static_cast<double>(ratios.right) * 100.0,
              static_cast<double>(ratios.bottom) * 100.0);
}

namespace {

// Where a panel that has strayed into the centre should go back to.
//
// `EditorLayout`'s region nodes are only filled in when the default layout is *built*, so on a run
// that loaded a saved layout they are all zero and cannot be used. The saved layout does know the
// answer, though, indirectly: whichever node this panel's registered neighbours are sitting in is
// the region, whatever id it happens to have this run. Falling back to that is what makes the
// repair work on exactly the layouts that need repairing.
ImGuiID homeNodeFor(DockRegion region, const EditorLayout& layout, const ImGuiDockNode* centre) {
    if (const std::uint32_t known = layout.regionNode(region); known != 0) {
        return static_cast<ImGuiID>(known);
    }
    for (const EditorPanel& sibling : editorPanels()) {
        if (sibling.region != region) {
            continue;
        }
        const ImGuiWindow* window = ImGui::FindWindowByName(sibling.id.data());
        if (window == nullptr || window->DockId == 0) {
            continue;
        }
        if (centre != nullptr && window->DockId == centre->ID) {
            continue;   // also stranded; it is not evidence of where the region is
        }
        return window->DockId;
    }
    return 0;
}

} // namespace

std::size_t enforceCanvasCentre(ImGuiID dockspace, const EditorLayout& layout) {
    ImGuiDockNode* centre = ImGui::DockBuilderGetCentralNode(dockspace);
    if (centre == nullptr) {
        return 0;
    }
    // Reapplied every run rather than once at build: `NoDockingOverMe` is not written to the .ini,
    // so without this the rule exists only until the first restart.
    centre->SetLocalFlags(centre->LocalFlags | ImGuiDockNodeFlags_NoTabBar |
                          ImGuiDockNodeFlags_NoDockingOverMe);

    std::size_t evicted = 0;

    // The other half of the rule, and the one that was missing: the canvas has to be *in* the
    // central node, not merely alone in it.
    //
    // `drawCanvasWindow` docks it with `ImGuiCond_FirstUseEver`, which fires once in the life of an
    // .ini and never again. Undocking a panel and docking it back rebuilds the dock tree, and a
    // rebuilt tree has new node ids -- so the canvas is left holding a `DockId` for a node that no
    // longer exists. Dear ImGui then floats it, and a borderless full-bleed window floating over the
    // dockspace is exactly the reported symptom: the world drawn under the panels.
    //
    // Repaired rather than prevented, because the tree can be rebuilt by any number of gestures and
    // the only reliable moment to check is every frame, which this already is.
    if (ImGuiWindow* canvas = ImGui::FindWindowByName(kCanvasWindow.data()); canvas != nullptr) {
        const ImGuiID actual = canvas->DockNode != nullptr ? canvas->DockNode->ID : canvas->DockId;
        if (actual != centre->ID) {
            ImGui::DockBuilderDockWindow(kCanvasWindow.data(), centre->ID);
            log::warn("editor: the canvas had come adrift of the centre node ({} rather than {}) "
                      "and has been docked back",
                      actual, centre->ID);
            ++evicted;
        }
    }

    // Backwards, because docking a window elsewhere removes it from this node's list.
    for (int i = centre->Windows.Size - 1; i >= 0; --i) {
        const ImGuiWindow* window = centre->Windows[i];
        if (window == nullptr || window->Name == nullptr) {
            continue;
        }
        const std::string_view name(window->Name);
        if (name == kCanvasWindow) {
            continue;
        }
        DockRegion region = DockRegion::Floating;
        if (const EditorPanel* panel = findEditorPanel(name); panel != nullptr) {
            region = panel->region;
        }
        // A panel with no registered home, or one whose region cannot be located, is floated --
        // visible and recoverable, where leaving it in the centre is neither.
        const ImGuiID home = homeNodeFor(region, layout, centre);
        ImGui::DockBuilderDockWindow(window->Name, home);
        log::warn("editor: '{}' was sharing the canvas's centre node and has been moved {}", name,
                  home != 0 ? "back beside its neighbours" : "out to a floating window");
        ++evicted;
    }
    // A panel that has not been shown yet has no window, so it is not in the node's list above --
    // it exists only as the settings the .ini was parsed into. Left alone, it would appear in the
    // centre for the one frame between being opened and being evicted, which is a flash of a panel
    // over the world every time a hidden panel is first shown.
    if (ImGuiContext* g = ImGui::GetCurrentContext(); g != nullptr) {
        for (ImGuiWindowSettings* settings = g->SettingsWindows.begin(); settings != nullptr;
             settings = g->SettingsWindows.next_chunk(settings)) {
            if (settings->DockId != centre->ID) {
                continue;
            }
            const char* name = settings->GetName();
            if (name == nullptr || std::string_view(name) == kCanvasWindow) {
                continue;
            }
            if (ImGui::FindWindowByName(name) != nullptr) {
                continue;   // live, and already handled above
            }
            DockRegion region = DockRegion::Floating;
            if (const EditorPanel* panel = findEditorPanel(name); panel != nullptr) {
                region = panel->region;
            }
            settings->DockId = homeNodeFor(region, layout, centre);
            log::warn("editor: '{}' was recorded in the canvas's centre node and has been moved {}",
                      name, settings->DockId != 0 ? "back beside its neighbours" : "out to float");
            ++evicted;
        }
    }

    if (evicted > 0) {
        // Dock positions live in ImGui's own .ini rather than in `EditorLayout`, so the repair is
        // persisted by marking that dirty. Without it the broken layout stays on disk and the fix
        // is redone on every launch -- which would work, but would also mean the warning above is
        // printed for ever.
        ImGui::MarkIniSettingsDirty();
    }
    return evicted;
}

CanvasRect drawCanvasWindow(std::uint64_t texture, std::uint32_t centreNode,
                            const std::function<void(const CanvasRect&, const PreviewFrame&)>& overlay,
                            const CanvasPlacement& placement, std::uint32_t outsideColour, const char* windowName) {
    CanvasRect rect;
    if (centreNode != 0) {
        ImGui::SetNextWindowDockID(centreNode, ImGuiCond_FirstUseEver);
    }
    // No padding and no scrolling: the image is the window, edge to edge. Padding here would show
    // as a band of panel colour around the world that resizes with the theme.
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    const bool open = ImGui::Begin(windowName != nullptr ? windowName : kCanvasWindow.data(), nullptr,
                                   ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
                                       ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoNavFocus);
    ImGui::PopStyleVar();
    if (open) {
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const ImVec2 size = ImGui::GetContentRegionAvail();
        rect.x = origin.x;
        rect.y = origin.y;
        rect.width = size.x;
        rect.height = size.y;

        // Where the picture goes. The default -- no placement, or one that could not be computed --
        // is the whole region, which is the canvas this editor has always had.
        PreviewFrame frame = placement ? placement(rect) : PreviewFrame{};
        if (!frame.valid()) {
            frame = previewFrameFromCanvas(rect);
        }
        if (texture != 0 && rect.valid()) {
            // `SetCursorScreenPos` rather than a dummy plus padding: the frame can be *outside* the
            // content region when the zoom overflows the canvas, and only an absolute position can
            // express that. ImGui clips the image to the window either way.
            ImGui::SetCursorScreenPos(ImVec2(frame.x, frame.y));
            ImGui::Image(static_cast<ImTextureID>(texture), ImVec2(frame.width, frame.height));
        }
        // The letterbox, under everything the editor draws. Four rectangles rather than one with a
        // hole, because ImGui's draw list has no hole; four is also what makes the frame's own
        // pixels provably untouched, which is the thing a dimming overlay must never get wrong.
        if (outsideColour != 0 && rect.valid() && frame.valid()) {
            ImDrawList* list = ImGui::GetWindowDrawList();
            const float x0 = rect.x;
            const float y0 = rect.y;
            const float x1 = rect.x + rect.width;
            const float y1 = rect.y + rect.height;
            const float fx0 = std::clamp(frame.x, x0, x1);
            const float fy0 = std::clamp(frame.y, y0, y1);
            const float fx1 = std::clamp(frame.x + frame.width, x0, x1);
            const float fy1 = std::clamp(frame.y + frame.height, y0, y1);
            list->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, fy0), outsideColour);   // above
            list->AddRectFilled(ImVec2(x0, fy1), ImVec2(x1, y1), outsideColour);   // below
            list->AddRectFilled(ImVec2(x0, fy0), ImVec2(fx0, fy1), outsideColour); // left
            list->AddRectFilled(ImVec2(fx1, fy0), ImVec2(x1, fy1), outsideColour); // right
        }
        // What decides whether a mouse event is the scene's. Asked here, while the canvas is the
        // current window, so that a panel, a popup or a menu over the canvas answers false.
        rect.hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows);
        rect.focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows);
        if (overlay) {
            overlay(rect, frame);
        }
    }
    ImGui::End();
    return rect;
}

bool beginStatusBar(const char* name) {
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_MenuBar;
    // The bar's contents sit in a menu bar inside it, which is what makes a single line of text
    // vertically centred in a window the height of one frame.
    if (ImGui::BeginViewportSideBar(name, ImGui::GetMainViewport(), ImGuiDir_Down,
                                    ImGui::GetFrameHeight(), flags)) {
        if (ImGui::BeginMenuBar()) {
            return true;
        }
    }
    ImGui::End();
    return false;
}

void endStatusBar() {
    ImGui::EndMenuBar();
    ImGui::End();
}

} // namespace avgen::ui
