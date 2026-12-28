#include "ui/control_panel.hpp"

#include "sonic/sonic_runtime.hpp"
#include "rendering/render_quality.hpp"

#include "ui/param_widget.hpp"

#include <cstring>

#include "app/frame_range.hpp"
#include "app/transport.hpp"

#include "ui/editor_shell.hpp"
#include "ui/shell/command_table.hpp"
#include "ui/viewport_overlay.hpp"
#include "ui/ui_logic.hpp"

#include "audio/audio_input.hpp"
#include "control/midi.hpp"
#include "core/log.hpp"
#include "platform/window.hpp"
#include "scene/authored_cut.hpp"
#include "scene/composition.hpp"
#include "app/job_system.hpp"
#include "ui/style.hpp"

#include <SDL3/SDL_misc.h>
#include "ui/world_context_menu.hpp"
#include "ui/theme.hpp"
#include "stage/staging.hpp"

#include <imgui.h>
#include <imgui_internal.h>
#include <implot.h>

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <cmath>
#include <limits>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace avgen::ui {

namespace {

constexpr std::size_t kBandHistory = 240;

// How long a change to the open-panel set waits before it reaches the disk. ImGui throttles its
// own ini the same way, and for the same reason: dragging down the View menu with the mouse held
// toggles items on the way past, and each of those should not be a file write.
constexpr double kLayoutSaveIntervalSeconds = 2.0;


const char* bandName(std::size_t i) {
    static const char* names[] = {"bass", "lowMid", "mid", "highMid", "treble"};
    return i < 5 ? names[i] : "?";
}

} // namespace

void ControlPanel::setLayoutStore(std::filesystem::path file, bool imguiHasSavedLayout) {
    layoutFile_ = std::move(file);
    if (auto r = layout_.load(layoutFile_); !r) {
        // A layout that will not parse is worth one line and nothing more: the defaults are
        // already in place, and refusing to start the editor over a preferences file would be a
        // worse answer than opening it arranged the way it ships.
        log::warn("editor layout: {}", r.error().message);
    }
    bool degenerateLayout = false;
    // A saved layout may have every panel in a region closed, and an empty dock node is collapsed
    // by ImGui so the centre expands into the space -- which is how a canvas ends up spanning to
    // the window edge with nothing beside it. Restoring one panel per side region keeps the world a
    // canvas rather than a backdrop, which is the whole point of the shell.
    if (const std::size_t reopened = layout_.ensureRegionsOccupied(); reopened > 0) {
        // Reopening the panel is not enough on its own. The dock *tree* is ImGui's and lives in its
        // own ini; a region whose panels were all closed has already been collapsed there, and a
        // window reopened into a collapsed node does not give the node its width back. The saved
        // arrangement was degenerate rather than merely unusual, so it is rebuilt.
        degenerateLayout = true;
        log::info("editor layout: a saved region was empty, so the canvas had taken its space; "
                  "rebuilding the default arrangement ({} panel(s) reopened)", reopened);
    }
    storedLayoutSignature_ = layout_.signature();
    // A dock tree restored from ImGui's own ini is somebody's arrangement and is left alone.
    // Without one there is nothing to keep, and the default has to exist before the first panel is
    // submitted or every panel spends its first frames floating over the world.
    // Rebuilt on a first run, and also when the saved arrangement was degenerate: reopening a
    // panel does not give a collapsed dock node its width back, and ImGui's own ini is the
    // authority on the tree.
    rebuildLayout_ = !imguiHasSavedLayout || degenerateLayout;
}

void ControlPanel::saveLayout() {
    if (layoutFile_.empty()) {
        return;
    }
    if (auto r = layout_.save(layoutFile_); !r) {
        log::warn("editor layout: {}", r.error().message);
        return;
    }
    storedLayoutSignature_ = layout_.signature();
    lastLayoutSave_ = ImGui::GetTime();
}

void ControlPanel::serviceLayoutStore() {
    if (layoutFile_.empty() || layout_.signature() == storedLayoutSignature_) {
        return;
    }
    if (ImGui::GetTime() - lastLayoutSave_ < kLayoutSaveIntervalSeconds) {
        return;
    }
    saveLayout();
}

void ControlPanel::restoreDefaultLayout() {
    layout_.restoreDefaults();
    rebuildLayout_ = true;
}

void ControlPanel::drawAdvanced(app::Engine& engine, const FrameStats& stats, ImGuiID dockspace, bool rebuildLayout) {
    if (rebuildLayout) {
        restoreDefaultLayout();
    }
    // ADR-2364: the World panel and the world editor share the one selection in the Studio store (they used to be
    // synchronised here once a frame); the store catches the editor's own writes up before the panels read them.
    // ADR-2294: the menu bar and the status bar are the Studio shell's now (ui/shell), and this panel's menu items are
    // registry commands (contributeCommands). The dockspace is the Advanced workspace's, made by the shell.
    // The emptiness check is asked once, on the first frame. Asking it every frame would rebuild
    // the default the moment a user dragged the last panel out of the tree, which is fighting them
    // over their own layout rather than restoring anything.
    const bool nothingToRestore = firstFrame_ && dockspaceIsEmpty(dockspace);
    firstFrame_ = false;
    if (rebuildLayout_ || nothingToRestore) {
        rebuildLayout_ = false;
        buildDefaultDockLayout(dockspace, layout_);
        // Docking brings the tab docked last to the front, so Sequence is also focused by name for the first frames.
        sequenceFrontFrames_ = 4;
    }

    // The centre is the canvas's alone, and that has to be reasserted every run rather than
    // trusted to the saved layout: ImGui writes `NoTabBar` into the .ini but not
    // `NoDockingOverMe`, so a panel dropped into the centre once stays there for ever, sharing one
    // rectangle with the world and with no tab bar to show that it is doing so.
    enforceCanvasCentre(dockspace, layout_);

    // The canvas before the panels, so the world is submitted whatever a panel does afterwards.
    // The editor runs inside it (ADR-092): the pointer is only the canvas's while the canvas is the
    // current window, and the canvas's rectangle is only known once ImGui has laid it out.
    statusAgeSeconds_ += static_cast<double>(ImGui::GetIO().DeltaTime);
    // ADR-246. Three things are handed to the canvas and all three come from one computation:
    // where the picture goes inside the window, what the letterbox is painted with, and -- through
    // the overlay -- which rectangle every coordinate conversion divides by.
    const app::RenderSettings* out = renderSettings;
    const std::uint32_t outW = out != nullptr ? out->width : 0;
    const std::uint32_t outH = out != nullptr ? out->height : 0;
    const bool framed = preview.showsOutputFrame() && outW > 0 && outH > 0;
    const float pixelScale = std::max(ImGui::GetIO().DisplayFramebufferScale.x, 1.0f);

    CanvasPlacement placement;
    if (!framed && pinnedCanvas) {
        // ADR-2363: the pinned render target, letterboxed at its own aspect. Every coordinate conversion divides by
        // this frame, so a click resolves to the pixel under it exactly as in the output preview.
        const std::uint32_t pinW = pinnedCanvas->first;
        const std::uint32_t pinH = pinnedCanvas->second;
        placement = [pinW, pinH, pixelScale](const CanvasRect& rect) {
            return fitOutputFrame(rect, pinW, pinH, PreviewZoom{}, pixelScale);
        };
    }
    if (framed) {
        placement = [&](const CanvasRect& rect) {
            // The pan is clamped against the *unpanned* frame every frame rather than only when a
            // drag ends: the canvas can be resized under a held pan (a panel opens, the window is
            // dragged to another display) and a pan that was legal at the old size can put the
            // whole frame off the new one.
            const PreviewFrame unpanned = fitOutputFrame(rect, outW, outH, preview.zoom, pixelScale);
            clampPreviewPan(rect, unpanned, preview.panX, preview.panY);
            return fitOutputFrame(rect, outW, outH, preview.zoom, pixelScale, preview.panX, preview.panY);
        };
    }
    std::uint32_t outside = 0;
    if (framed) {
        switch (preview.outside) {
        case OutsideFrame::Show: outside = 0; break;
        case OutsideFrame::Dim: outside = IM_COL32(0, 0, 0, 150); break;
        case OutsideFrame::Hide: outside = palette().ground | IM_COL32(0, 0, 0, 255); break;
        }
    }
    // ADR-1026: while projecting, the frame is rendered for the projector and the workspace shows no
    // picture -- drawing it here would only spend the editor's GPU time on a copy nobody needs.
    const std::uint64_t shownTexture = projection.active ? 0 : canvasTexture;
    canvas_ = drawCanvasWindow(shownTexture, layout_.regionNode(DockRegion::Centre),
                               [&](const CanvasRect& rect, const PreviewFrame& frame) {
                                   previewFrame_ = frame;
                                   drawViewportEditor(engine, rect, frame);
                               },
                               placement, outside);
    noteCanvasDrawn(); // ADR-3063
    // What the host will render at next frame. Computed here because this is where the frame's
    // size is known, and stored rather than recomputed by the host so the extent the picture is
    // rendered at and the rectangle it is drawn into cannot come to disagree.
    if (framed && previewFrame_.valid()) {
        previewRender_ = previewRenderExtent(previewFrame_, outW, outH, pixelScale, preview.quality,
                                             maxTextureDimension != 0 ? maxTextureDimension
                                                                      : kMaxOutputDimension);
    } else {
        previewRender_ = PreviewRender{};
    }
    if (projection.active && canvas_.valid()) {
        ImDrawList* list = ImGui::GetForegroundDrawList();
        const char* note = "Projecting -- the picture is on the projection window";
        const ImVec2 sz = ImGui::CalcTextSize(note);
        list->AddText(ImVec2(canvas_.x + (canvas_.width - sz.x) * 0.5f, canvas_.y + (canvas_.height - sz.y) * 0.5f),
                      IM_COL32(200, 200, 200, 255), note);
    }
    drawPanels(engine, stats);
    serviceLayoutStore();
}

void ControlPanel::drawInspectCanvas(app::Engine& engine, ImGuiID node,
                                     const std::function<bool(const CanvasRect&)>& overlay, const char* windowName) {
    const std::uint64_t shownTexture = projection.active ? 0 : canvasTexture;
    bool overChrome = false;
    // ADR-2363: a pinned render target is letterboxed at its own aspect here too, so a pick resolves to its pixel.
    CanvasPlacement placement;
    if (pinnedCanvas) {
        const std::uint32_t pinW = pinnedCanvas->first;
        const std::uint32_t pinH = pinnedCanvas->second;
        const float pixelScale = std::max(ImGui::GetIO().DisplayFramebufferScale.x, 1.0f);
        placement = [pinW, pinH, pixelScale](const CanvasRect& rect) {
            return fitOutputFrame(rect, pinW, pinH, PreviewZoom{}, pixelScale);
        };
    }
    canvas_ = drawCanvasWindow(
        shownTexture, node,
        [&](const CanvasRect& rect, const PreviewFrame& frame) {
            previewFrame_ = frame;
            if (!rect.valid()) {
                return;
            }
            const CanvasRect image = frame.valid() ? frame.asCanvasRect(rect.hovered) : rect;
            const float aspect = image.width / std::max(image.height, 1.0f);
            // ADR-2751: Inspect's clean view draws and answers nothing of the editor (Edit's canvas is not Inspect's).
            const bool inspectCanvas = windowName != nullptr && std::string_view(windowName).find("inspect.canvas") != std::string_view::npos;
            if (!(editor.cleanView && inspectCanvas)) {
                EditorInput input = editorInputFromImGui(image);
                if (cmdDragLooks && ((ImGui::GetIO().KeySuper && input.leftDown) || leftOffEditor)) {
                    input.cameraDrag = true;
                }
                editor.update(engine, worldBuilder.library(), engine.scene().camera, aspect, input);
                drawViewportOverlay(editor, engine.scene().camera, image, aspect);
            }
            if (overlay) {
                overChrome = overlay(image);
            }
        },
        placement, 0, windowName);
    noteCanvasDrawn(); // ADR-3063
    if (overChrome) {
        canvas_.hovered = false;
    }
    previewRender_ = PreviewRender{}; // the canvas's own size: Inspect shows no output frame
    if (projection.active && canvas_.valid()) {
        ImDrawList* list = ImGui::GetForegroundDrawList();
        const char* note = "Projecting -- the picture is on the projection window";
        const ImVec2 sz = ImGui::CalcTextSize(note);
        list->AddText(ImVec2(canvas_.x + (canvas_.width - sz.x) * 0.5f, canvas_.y + (canvas_.height - sz.y) * 0.5f),
                      IM_COL32(200, 200, 200, 255), note);
    }
}

// ---- ADR-2294: this panel's menu items, as registry commands -------------------------------------------------------
//
// The items are declared in ui/shell/command_table.cpp (id, label, menu, keys); this binds what each one does and when
// it can. The callbacks are read when a command runs, not when it is bound, so a host that sets them later is honoured.
void ControlPanel::contributeCommands(shell::CommandRegistry& registry, app::Engine& engine) {
    app::Engine* e = &engine;
    const auto bindCallback = [&registry](const char* id, std::function<void()>* callback,
                                          std::function<session::Gate()> gate = {}) {
        registry.rebind(
            id,
            [callback] {
                if (*callback) {
                    (*callback)();
                }
            },
            [callback, gate] {
                if (!*callback) {
                    return session::Gate{session::GateState::Disabled, "Not available in this session", {}};
                }
                return gate ? gate() : session::Gate::ok();
            });
    };
    // ---- File ----
    bindCallback(shell::cmd::kNewProject, &onNewProject);
    bindCallback(shell::cmd::kOpenProject, &onOpenProject);
    // Save to the project's own path; with none, Save As (Cmd+S must never silently do nothing).
    registry.rebind(shell::cmd::kSaveProject, [this, e] {
        if (!e->projectPath().empty() && onSaveProjectHere) {
            onSaveProjectHere();
        } else if (onSaveProject) {
            onSaveProject();
        }
    });
    bindCallback(shell::cmd::kSaveProjectAs, &onSaveProject);
    bindCallback("file.export_bundle", &onExportBundle);
    bindCallback("file.open_audio", &onOpenAudio);
    bindCallback("file.open_scene", &onOpenScene);
    bindCallback("file.open_environment", &onOpenEnvironment);
    bindCallback("file.add_background_shader", &onOpenShader);
    bindCallback("file.add_post_shader", &onOpenPostShader);
    bindCallback("file.orb_scene", &onOrbScene);
    bindCallback("file.save_scene_as", &onSaveScene);

    // ---- Edit: the one EditSystem (ADR-101), labels saying what will happen ----
    const auto bindEdit = [this, e, &registry](const char* id, app::EditAction action) {
        registry.rebind(
            id, [this, e, action] { static_cast<void>(edits->execute(action, *e)); },
            [this, action] {
                if (edits == nullptr) {
                    return session::Gate{session::GateState::Hidden, "no edit system", {}};
                }
                // C1: while an agent task holds the writer, every action that writes says why it cannot.
                if (edits->writesProjectNow(action)) {
                    if (std::string why = edits->writeRefusal(); !why.empty()) {
                        return session::Gate{session::GateState::Busy, std::move(why), "when the task ends or is stopped"};
                    }
                }
                return edits->canExecute(action) ? session::Gate::ok()
                                                 : session::Gate{session::GateState::Disabled, "Nothing to do", {}};
            });
        if (shell::Command* c = const_cast<shell::Command*>(registry.find(id)); c != nullptr) {
            c->labelFn = [this, action] {
                return edits != nullptr ? edits->menuLabel(action) : std::string(app::editActionName(action));
            };
        }
    };
    bindEdit(shell::cmd::kUndo, app::EditAction::Undo);
    bindEdit(shell::cmd::kRedo, app::EditAction::Redo);
    bindEdit("edit.cut", app::EditAction::Cut);
    bindEdit("edit.copy", app::EditAction::Copy);
    bindEdit("edit.paste", app::EditAction::Paste);
    bindEdit("edit.duplicate", app::EditAction::Duplicate);
    bindEdit("edit.delete", app::EditAction::Delete);
    bindEdit("edit.select_all", app::EditAction::SelectAll);
    bindEdit("edit.select_none", app::EditAction::SelectNone);

    // ---- Camera ----
    registry.rebind(
        "camera.enable_director",
        [this] {
            if (onDirectCamera) {
                onDirectCamera();
            }
        },
        [this, e] {
            // Directing needs a track to cut to and something to point at; the reason says which is missing.
            const scene::Composition* composition = e->composition();
            const bool haveHeroes =
                (composition != nullptr && !composition->heroes().empty()) ||
                (worldBuilder.lastWorld && !worldBuilder.lastWorld->composed.plan.heroes.empty());
            if (!onDirectCamera) {
                return session::Gate{session::GateState::Disabled, "Not available in this session", {}};
            }
            if (e->track() == nullptr) {
                return session::Gate{session::GateState::Disabled,
                                     "Load audio first: the camera is cut to the track's structure", {}};
            }
            if (!haveHeroes) {
                return session::Gate{session::GateState::Disabled,
                                     "Nothing to travel to: star an object in World > Objects to make it a hero, or "
                                     "generate a world",
                                     {}};
            }
            return session::Gate::ok();
        });
    registry.rebind(
        "camera.disable_director",
        [this] {
            if (onClearCameraAutomation) {
                onClearCameraAutomation();
            }
        },
        [this, e] {
            return onClearCameraAutomation && e->timeline().isAutomated("camera/position")
                       ? session::Gate::ok()
                       : session::Gate{session::GateState::Disabled, "The Auto-director is not directing", {}};
        });
    registry.rebind(
        "camera.resume_director",
        [this] {
            if (onResumeDirector) {
                onResumeDirector();
            }
        },
        [this, e] {
            return onResumeDirector && e->directorParked()
                       ? session::Gate::ok()
                       : session::Gate{session::GateState::Disabled,
                                       "Nothing to resume: the director has not been set aside", {}};
        });

    // ---- View: the legacy panels (the Advanced workspace) and the layout ----
    for (const EditorPanel& panel : editorPanels()) {
        const std::string id = shell::panelCommandId(panel.id);
        const std::string_view panelId = panel.id;
        registry.rebind(id, [this, panelId] {
            const bool on = !layout_.visible(panelId);
            layout_.setVisible(panelId, on);
            if (on && onRevealAdvanced) {
                onRevealAdvanced();
            }
        });
        if (shell::Command* c = const_cast<shell::Command*>(registry.find(id)); c != nullptr) {
            c->checked = [this, panelId] { return layout_.visible(panelId); };
        }
    }
    // ADR-3012: fold or unfold the Sequence panel's picked group.
    registry.rebind(
        shell::cmd::kToggleTimelineGroup, [this, e] { (void)sequence.toggleSelectedGroup(*e); },
        [this, e] {
            if (!layout_.visible("Sequence")) {
                return session::Gate{session::GateState::Disabled, "The Sequence panel is not open", {}};
            }
            return sequence.hasGroupToToggle(*e)
                       ? session::Gate::ok()
                       : session::Gate{session::GateState::Disabled, "Pick a group or a track in a group", {}};
        });
    registry.rebind(
        shell::cmd::kRevealTimelineTrack, [this, e] { (void)sequence.revealSelected(*e); },
        [this] {
            return layout_.visible("Sequence") && sequence.selection() == SequencePanel::Selection::Actor
                       ? session::Gate::ok()
                       : session::Gate{session::GateState::Disabled, "Select a track in the Sequence panel", {}};
        });
    registry.rebind("view.restore_layout", [this] {
        restoreDefaultLayout();
        if (onRevealAdvanced) {
            onRevealAdvanced();
        }
    });
    registry.rebind("view.save_layout", [this] {
        if (const char* ini = ImGui::GetIO().IniFilename; ini != nullptr) {
            ImGui::SaveIniSettingsToDisk(ini);
        }
        saveLayout();
    });

    // ---- Help: every entry opens the Help panel on a topic ----
    const auto bindHelp = [this, &registry](const char* id, const char* topic) {
        registry.rebind(id, [this, topic] { openHelpTopic(topic); });
    };
    bindHelp("help.contents", "start/welcome");
    bindHelp("help.how_it_works", "start/how-it-works");
    bindHelp("help.interface", "start/interface");
    bindHelp("help.shortcuts", "reference/keyboard-shortcuts");
    bindHelp("help.modulation", "modulation/recipes");
    bindHelp("help.troubleshooting", "troubleshooting/index");
    bindHelp("help.performance", "performance/diagnosis");
}

void ControlPanel::showRoute(const std::string& source, const std::string& target) {
    world.focusRouteSource = source;
    world.focusRouteTarget = target;
    // ADR-2980: the list opens on that parameter's routes only; "Show all" brings the rest back.
    routesFilterPath_ = target;
    routesTabWanted_ = true;
    revealPanel("Modulation");
    ImGui::SetWindowFocus("Modulation");
}

void ControlPanel::revealPanel(std::string_view panelId) {
    layout_.setVisible(panelId, true);
    if (onRevealAdvanced) {
        onRevealAdvanced();
    }
}

void ControlPanel::openHelpTopic(const std::string& topic) {
    if (bool* open = layout_.slot("Help"); open != nullptr) {
        *open = true;
    }
    help.open(topic);
    if (onRevealAdvanced) {
        onRevealAdvanced();
    }
}

// The lists inside the File menu: data, not commands (ADR-2294). Drawn by the shell after File's first section.
void ControlPanel::drawMenuExtension(std::string_view menu, int section) {
    if (menu != "File" || section != 0) {
        return;
    }
    if (ImGui::BeginMenu("Open Recent", !recentProjects.empty())) {
        // Two entries called `night-shift.json` -- one in this checkout, one in a worktree -- are not duplicates; the
        // label says which is which, and only the ambiguous ones grow.
        const std::vector<std::string> labels = ui::uniqueFileLabels(recentProjects);
        for (std::size_t i = 0; i < recentProjects.size(); ++i) {
            const std::filesystem::path& recent = recentProjects[i];
            // By index, not by label: an id that repeats is a menu item that answers to the wrong click.
            ImGui::PushID(static_cast<int>(i));
            const std::string& label = i < labels.size() ? labels[i] : recent.filename().string();
            if (ImGui::MenuItem(label.c_str()) && onOpenRecent) {
                onOpenRecent(recent);
            }
            if (ImGui::IsItemHovered()) {
                tooltip("%s", recent.string().c_str());
            }
            ImGui::PopID();
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Earlier Versions", static_cast<bool>(earlierVersions))) {
        const std::vector<std::string> names = earlierVersions();
        for (const std::string& name : names) {
            if (ImGui::MenuItem(name.c_str()) && onRestoreVersion) {
                onRestoreVersion(name);
            }
        }
        if (names.empty()) {
            ImGui::MenuItem("None yet", nullptr, false, false);
        }
        ImGui::EndMenu();
    }
    // The examples index: Live (`"live": true`, made to be played) and Offline (made to be rendered), each headed by
    // family. An entry whose files are missing stays listed, greyed, with what is missing in the tooltip.
    const auto exampleMenu = [&](const char* title, bool live) {
        const auto sections = app::exampleSections(examples, live);
        if (!ImGui::BeginMenu(title, !sections.empty())) {
            return;
        }
        for (std::size_t s = 0; s < sections.size(); ++s) {
            if (s > 0) {
                ImGui::Separator();
            }
            ImGui::TextDisabled("%s", sections[s].category.c_str());
            for (const std::size_t i : sections[s].entries) {
                const app::ExampleInfo& ex = examples[i];
                const app::ExampleStatus status = app::exampleStatus(ex);
                const bool openable = status.readiness != app::ExampleReadiness::Unavailable;
                const std::string label = app::exampleLabel(ex, status);
                if (ImGui::MenuItem(label.c_str(), nullptr, false, openable) && onOpenExample) {
                    onOpenExample(ex);
                }
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    const std::string text = app::exampleTooltip(ex, status);
                    if (!text.empty()) {
                        tooltip("%s", text.c_str());
                    }
                }
            }
        }
        ImGui::EndMenu();
    };
    if (ImGui::BeginMenu(app::kExamplesMenu, !examples.empty())) {
        exampleMenu(app::kLiveExamplesMenu, true);
        exampleMenu(app::kOfflineExamplesMenu, false);
        ImGui::EndMenu();
    }
    // The Engineering Lab Suite (ADR-261), shown as the Test Scenes menu: opening a lab is opening a scene, with its overlay profile; every lab is
    // listed with its status, and one with no fixture is greyed.
    if (ImGui::BeginMenu("Test Scenes")) {
        for (const labs::LabDescriptor& lab : labs::labs()) {
            const bool openable = !lab.fixture.empty() && onOpenLab;
            const std::string label = lab.status == labs::LabStatus::Built
                                          ? std::string(lab.title)
                                          : fmt::format("{}  ({})", lab.title, labs::statusName(lab.status));
            if (ImGui::MenuItem(label.c_str(), nullptr, false, openable)) {
                onOpenLab(lab);
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                tooltip("%s\n\nCovers: %s\nNot covered: %s%s", std::string(lab.question).c_str(),
                        std::string(lab.owns).c_str(), std::string(lab.doesNotOwn).c_str(),
                        lab.fixture.empty() ? "\n\nNot available yet." : "");
            }
        }
        ImGui::EndMenu();
    }
}

void ControlPanel::drawPanels(app::Engine& engine, const FrameStats& stats) {
    struct FrontCountdown {
        int& n;
        ~FrontCountdown() {
            if (n > 0) {
                --n;
            }
        }
    } frontCountdown{sequenceFrontFrames_};
    // A panel is its registry entry plus its body. The size is only ever used when the panel is
    // floating; docked, the node decides. The dock hint applies to a window ImGui has no settings
    // for -- a brand-new panel lands in its own region instead of over the world, and one the user
    // deliberately tore off stays torn off.
    // `edits`: the panel writes the project, so it is drawn disabled while an agent task holds the writer (C1).
    const auto panel = [this](std::string_view id, ImVec2 floatingSize, auto&& body, bool edits = true) {
        bool* open = layout_.slot(id);
        if (open == nullptr || !*open) {
            return;
        }
        const EditorPanel* entry = findEditorPanel(id);
        if (entry != nullptr) {
            if (const std::uint32_t node = layout_.regionNode(entry->region); node != 0) {
                ImGui::SetNextWindowDockID(node, ImGuiCond_FirstUseEver);
            }
        }
        ImGui::SetNextWindowSize(floatingSize, ImGuiCond_FirstUseEver);
        if (sequenceFrontFrames_ > 0 && id == "Sequence") {
            ImGui::SetNextWindowFocus();
        }
        if (ImGui::Begin(id.data(), open)) {
            // Every panel in the editor wraps its prose, declared once, here, because this lambda
            // is the only place a panel window is begun. Before it there was exactly one
            // `PushTextWrapPos` in the whole of `src/ui` and every explanatory line in the
            // application ran off the side of its panel and stopped mid-sentence -- the Control
            // panel's project warnings ended at "unknown target parameter 'atmos/", which is
            // information the application drew and nobody could read.
            //
            // It does NOT reach into child windows: ImGui resets the wrap position per window, so
            // each `BeginChild` that holds prose carries its own guard (Help's article, Settings'
            // content, the AI conversation, the graph inspector).
            const WrapText wrapPanelText;
            const bool locked = writeLocked && edits;
            if (locked) {
                ImGui::BeginDisabled();
            }
            // Reserve a column for labels. ImGui draws a widget's label to its *right*, and these
            // panels are full of sliders at the default item width -- which is most of the window --
            // so every label ran off the edge and was clipped: "Foreground" read as "Foregroun",
            // "material/baseColor" as "material/b". From inside a narrow docked panel that looks
            // like the panel is underlapping whatever is beside it.
            //
            // A negative item width means "stop this far short of the right edge", so this is the
            // label column. Proportional with a floor, because a fixed pixel column is either
            // wasteful in a wide panel or useless in a narrow one, and a proportional one alone
            // collapses to nothing when somebody drags a splitter in.
            // Sized from a real label rather than a guessed fraction. The first attempt reserved
            // 42% of the panel and "Foreground" still lost its last character: the column has to
            // hold the widest label these panels actually use, not a proportion that looks about
            // right. Measured against the font in use, so it follows the DPI scale.
            const float avail = ImGui::GetContentRegionAvail().x;
            const float labelColumn =
                ImGui::CalcTextSize("Bioluminescence").x + ImGui::GetStyle().ItemInnerSpacing.x * 2.0f;
            // Never more than half the panel: past that the slider becomes unusable, and a label
            // that cannot fit is better truncated than a control that cannot be dragged.
            ImGui::PushItemWidth(-std::min(labelColumn, avail * 0.5f));
            body();
            ImGui::PopItemWidth();
            if (locked) {
                ImGui::EndDisabled();
            }
        }
        ImGui::End();
    };
    // The transport is navigation, not an edit: it stays live inside a locked panel.
    const auto live = [this](auto&& draw) {
        if (writeLocked) {
            ImGui::EndDisabled();
        }
        draw();
        if (writeLocked) {
            ImGui::BeginDisabled();
        }
    };

    panel("World Builder", ImVec2(400, 620), [&] { drawWorldBuilderWindow(engine); });
    panel("Edit", ImVec2(400, 640), [&] { drawEditWindow(engine); });
    panel("World", ImVec2(460, 520), [&] { drawWorldWindow(engine); });
    panel("Composition", ImVec2(460, 640), [&] { composition.draw(engine); });
    panel("Sequence", ImVec2(900, 420), [&] {
        // The transport across the top of the timeline, where the timeline is. Drawn here rather
        // than inside SequencePanel so that one TransportBar serves both places and the time format
        // a person picks in one is the format they get in the other.
        live([&] { transport.draw(engine); });
        ImGui::Separator();
        // The sequencer joins the editor's one undo stack rather than keeping its own; see the note
        // on `SequencePanel::edits`.
        sequence.edits = edits;
        sequence.draw(engine);
    });
    // Measurement and performer panels: not project edits (MIDI is the performer's control, A5 O-A5-2).
    panel("Performance", ImVec2(560, 700), [&] { drawPerformanceDashboard(engine, stats); }, false);
    panel("Analysis", ImVec2(520, 620), [&] { drawAnalysis(engine); }, false);
    panel("MIDI", ImVec2(900, 520), [&] { midi.draw(engine); }, false); // ADR-1704
    panel("Modulation", ImVec2(560, 420), [&] { drawModulation(engine); });
    panel("Graph", ImVec2(900, 560), [&] { drawGraphWindow(engine); });
    // Full item width: the label column the other panels reserve is for sliders, and an article
    // laid out against it would wrap two inches short of the panel edge.
    if (bool* open = layout_.slot("Help"); open != nullptr && *open) {
        help.openFlag = open;
        if (const std::uint32_t node = layout_.regionNode(DockRegion::Right); node != 0) {
            ImGui::SetNextWindowDockID(node, ImGuiCond_FirstUseEver);
        }
        ImGui::SetNextWindowSize(ImVec2(560, 720), ImGuiCond_FirstUseEver);
        if (ImGui::Begin("Help", open)) {
            const WrapText wrapPanelText;
            help.draw();
        }
        ImGui::End();
    }
    panel("Director", ImVec2(520, 640), [&] { director.draw(engine); }, false);
}

void ControlPanel::drawGraphWindow(app::Engine& engine) {
    // `comp`, not `composition`: this class has a `composition` member (the CompositionPanel), and a
    // local of the same name shadows it. Harmless here, and exactly the kind of thing that is not
    // harmless the day somebody adds a line to this function meaning the panel.
    scene::Composition* comp = engine.composition();
    if (comp == nullptr) {
        ImGui::TextDisabled("The current scene is not a composition, so it cannot hold a graph.");
        return;
    }
    graphEditor.onChanged = [comp] { comp->markGraphDirty(); };
    graphEditor.draw(comp->graph());
    if (!comp->graphWarnings().empty()) {
        ImGui::Separator();
        for (const std::string& warning : comp->graphWarnings()) {
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.4f, 1.0f), "%s", warning.c_str());
        }
    }
}

void ControlPanel::drawWorldBuilderWindow(app::Engine& engine) {
    if (jobs == nullptr || builder == nullptr) {
        ImGui::TextDisabled("The world builder is not available in this session.");
        return;
    }
    // Installing is a scene mutation, so it happens here on the UI thread rather than on the
    // worker that composed it.
    worldBuilder.applyFinished(engine, *builder, editor.history());
    worldBuilder.draw(engine, *jobs, *builder);
    // Generating replaces the composer's own nodes, so anything selected that it took away has to
    // go out of the selection rather than sit there as a name with no object (ADR-092).
    editor.reconcile(engine);
}

void ControlPanel::drawViewportEditor(app::Engine& engine, const CanvasRect& rect,
                                     const PreviewFrame& frame) {
    if (!rect.valid()) {
        return;
    }
    // The frame, not the window. This one substitution is the whole of ADR-246's §10.2 answer: the
    // image was drawn by a projection built from the frame's aspect ratio, so a conversion that
    // divided by the window's would put every gizmo handle, every selection outline and every
    // picked ray out by the width of the letterbox -- close enough to look right, which is why it
    // would have survived a screenshot.
    //
    // In Workspace mode the frame *is* the window, so nothing about the old behaviour changes.
    const CanvasRect image = frame.valid() ? frame.asCanvasRect(rect.hovered) : rect;
    const float aspect = image.width / std::max(image.height, 1.0f);
    EditorInput input = editorInputFromImGui(image);
    if (cmdDragLooks && ImGui::GetIO().KeySuper && input.leftDown) {
        input.cameraDrag = true;
    }
    editor.update(engine, worldBuilder.library(), engine.scene().camera, aspect, input);
    // AVGEN_EDITOR_TRACE=1 prints the editor's per-frame inputs and what it made of them. The
    // editor's wiring is the half of it that no unit test reaches and that this machine cannot
    // screenshot, so it needs a way to say what it saw (ADR-092).
    static const bool trace = std::getenv("AVGEN_EDITOR_TRACE") != nullptr;
    if (trace) {
        log::info("editor: mode={} over={} ndc=({:.2f},{:.2f}) down={} armed={} ground={} n={}",
                  editorModeName(editor.mode), input.overCanvas, input.ndc.x, input.ndc.y,
                  input.leftDown, editor.preview().armed, editor.preview().ground.valid,
                  editor.preview().instances.size());
    }
    // In Output Preview mode the editor's overlays are suppressed (spec §10.1): the mode exists to
    // look at the picture, and a gizmo over it is the one thing guaranteed not to be in the
    // deliverable. Navigation and selection still work -- this hides the drawing, not the editor --
    // and the toolbar's mode selector is the obvious way back, which is what §10.1 asks be
    // "consistent, discoverable, and documented".
    const bool chrome = preview.mode != PreviewViewMode::OutputPreview;
    if (chrome) {
        drawViewportOverlay(editor, engine.scene().camera, image, aspect);
        drawViewportHud(editor, image);
    }
    drawPreviewGuides(frame);
    drawCanvasActivity(engine, rect);
    drawCanvasContextMenu(engine, rect);
    drawPreviewToolbar(engine, rect);
}

// ---- the preview's guides (spec §9) ------------------------------------------------------------
//
// Editor presentation, drawn into the canvas *window's* draw list. That is the same rule
// `drawCanvasActivity` states and it is what makes "guides are not rendered into the scene or
// export" (§9.1) true by construction rather than by care: this draw list only ever reaches the
// main window's swapchain image, and the offline renderer builds its own engine from the project
// file and never runs any of this code at all.
void ControlPanel::drawPreviewGuides(const PreviewFrame& frame) {
    if (!preview.showsOutputFrame() || !frame.valid()) {
        return;
    }
    ImDrawList* list = ImGui::GetWindowDrawList();
    if (list == nullptr) {
        return;
    }
    const GuideSettings& g = preview.guides;
    const ImVec2 a(frame.x, frame.y);
    const ImVec2 b(frame.x + frame.width, frame.y + frame.height);

    if (g.frameBorder) {
        // Two strokes, dark under light: a single hairline vanishes over a bright sky and over a
        // dark forest in turn, and the frame edge is the one line in this feature that must be
        // findable on every possible image.
        list->AddRect(ImVec2(a.x - 1.0f, a.y - 1.0f), ImVec2(b.x + 1.0f, b.y + 1.0f),
                      IM_COL32(0, 0, 0, 160), 0.0f, 0, 3.0f);
        list->AddRect(a, b, IM_COL32(255, 255, 255, 200), 0.0f, 0, 1.0f);
    }
    if (g.thirds) {
        const ImU32 colour = IM_COL32(255, 255, 255, 70);
        for (int i = 1; i <= 2; ++i) {
            const float t = static_cast<float>(i) / 3.0f;
            const float x = frame.x + frame.width * t;
            const float y = frame.y + frame.height * t;
            list->AddLine(ImVec2(x, a.y), ImVec2(x, b.y), colour, 1.0f);
            list->AddLine(ImVec2(a.x, y), ImVec2(b.x, y), colour, 1.0f);
        }
    }
    if (g.centreCross) {
        const ImU32 colour = IM_COL32(255, 255, 255, 120);
        const float cx = frame.x + frame.width * 0.5f;
        const float cy = frame.y + frame.height * 0.5f;
        const float arm = std::min(frame.width, frame.height) * 0.03f;
        list->AddLine(ImVec2(cx - arm, cy), ImVec2(cx + arm, cy), colour, 1.0f);
        list->AddLine(ImVec2(cx, cy - arm), ImVec2(cx, cy + arm), colour, 1.0f);
    }
    if (g.safeAreas) {
        const auto box = [&](float fraction, ImU32 colour, const char* label) {
            const GuideRect r = insetFrame(frame, fraction);
            list->AddRect(ImVec2(r.x, r.y), ImVec2(r.x + r.width, r.y + r.height), colour, 0.0f, 0,
                          1.0f);
            // Inside the box and hard against its corner, so a label never sits over the subject --
            // §9.1: "Labels, if provided, do not obscure the scene."
            if (r.width > 120.0f && r.height > 40.0f) {
                list->AddText(ImVec2(r.x + 4.0f, r.y + 2.0f), colour, label);
            }
        };
        box(preview.guides.safe.actionFraction, IM_COL32(255, 210, 90, 140), "action");
        box(preview.guides.safe.titleFraction, IM_COL32(120, 200, 255, 140), "title");
    }
}


// ---- the output resolution (spec §5.2, §5.3) ----------------------------------------------------
//
// One function, drawn in two places -- the preview toolbar and the Render panel. Two surfaces
// editing one setting through two bits of code is how they come to disagree about what is valid,
// and the resolution is the setting where disagreeing matters most: the preview would be framing
// the shot at a size the render then refuses.
bool ControlPanel::drawOutputResolutionControls(app::RenderSettings& output) {
    bool changed = false;
    const std::uint32_t cap = maxTextureDimension != 0 ? maxTextureDimension : kMaxOutputDimension;

    // The boxes hold the *pending* numbers, which are the last thing typed rather than the last
    // thing accepted. §5.3: "Preserve the last valid configuration if the new value is rejected" --
    // and equally, do not silently put the old number back under someone who is halfway through
    // typing a new one.
    if (pendingOutputWidth_ == 0 || (outputError_.empty() && (pendingOutputWidth_ != output.width ||
                                                              pendingOutputHeight_ != output.height))) {
        pendingOutputWidth_ = output.width;
        pendingOutputHeight_ = output.height;
    }

    const std::string current = fmt::format("{} x {}", output.width, output.height);
    ImGui::SetNextItemWidth(150.0f);
    if (ImGui::BeginCombo("##output-preset", current.c_str())) {
        for (const OutputPreset& preset : outputPresets()) {
            const std::string label =
                fmt::format("{}  {} x {}  ({})", preset.label, preset.width, preset.height,
                            aspectLabel(preset.width, preset.height));
            const bool selected = output.width == preset.width && output.height == preset.height;
            if (ImGui::Selectable(label.c_str(), selected)) {
                // A preset is known-good by construction (a unit test proves every one of them
                // validates), so it clears any error the custom boxes left standing.
                output.width = preset.width;
                output.height = preset.height;
                pendingOutputWidth_ = preset.width;
                pendingOutputHeight_ = preset.height;
                outputError_.clear();
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::TextDisabled("%s", aspectLabel(output.width, output.height).c_str());
    if (ImGui::IsItemHovered()) {
        tooltip("The output's aspect ratio, derived from its width and height.");
    }

    int custom[2] = {static_cast<int>(pendingOutputWidth_), static_cast<int>(pendingOutputHeight_)};
    ImGui::SetNextItemWidth(150.0f);
    const bool edited = ImGui::InputInt2("custom", custom);
    const bool commit = edited && ImGui::IsItemDeactivatedAfterEdit();
    if (edited) {
        pendingOutputWidth_ = static_cast<std::uint32_t>(std::max(0, custom[0]));
        pendingOutputHeight_ = static_cast<std::uint32_t>(std::max(0, custom[1]));
    }
    if (edited || commit) {
        // Validated as 64-bit against the *adapter's* limit, and applied only if it passes. A
        // rejected size never reaches `RenderSettings`, so no GPU resource is ever allocated for
        // one (spec §5.3: "Avoid allocating a render target until the configuration is valid").
        const auto ok = validateOutputResolution(static_cast<std::uint64_t>(std::max(0, custom[0])),
                                                 static_cast<std::uint64_t>(std::max(0, custom[1])), cap);
        if (ok) {
            outputError_.clear();
            if (output.width != pendingOutputWidth_ || output.height != pendingOutputHeight_) {
                output.width = pendingOutputWidth_;
                output.height = pendingOutputHeight_;
                changed = true;
            }
        } else {
            outputError_ = ok.error().message;
        }
    }
    if (!outputError_.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(palette().error));
        ImGui::TextWrapped("%s", outputError_.c_str());
        ImGui::PopStyleColor();
        ImGui::TextDisabled("still rendering at %u x %u", output.width, output.height);
    }
    return changed;
}

// ---- the preview toolbar (spec §8.1) ------------------------------------------------------------
//
// Drawn inside the canvas window, over the top edge of the picture, rather than as a panel. The
// canvas is the point of this editor (ADR-076) and a permanent strip of chrome above it would cost
// the world a row of pixels in every session, including the ones that never use the preview. It
// collapses to a single chevron, and it is absent entirely in Workspace mode until the mode
// selector is reached for.
void ControlPanel::drawPreviewToolbar(app::Engine& engine, const CanvasRect& rect) {
    static_cast<void>(engine);
    if (!rect.valid()) {
        return;
    }
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 4.0f);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(
                                                (palette().panel & 0x00FFFFFFu) | IM_COL32(0, 0, 0, 205)));
    const float height = ImGui::GetFrameHeight() + ImGui::GetStyle().WindowPadding.y * 2.0f;
    // Bottom-centred. The width has to be measured rather than predicted -- the bar auto-sizes to
    // whichever controls the current mode shows -- so this uses what the last frame came out at.
    // Before the first measurement the collapsed width is the better guess of the two: it is exact
    // when the bar is collapsed, and when it is not, one frame of a too-far-right bar is less
    // visible than one frame of a bar centred as though it had no width at all.
    const float measured = previewToolbarWidth_ > 0.0f ? previewToolbarWidth_ : 34.0f;
    const ToolbarOrigin origin = previewToolbarOrigin(rect, measured, height);
    ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y));
    if (ImGui::BeginChild("preview-toolbar", ImVec2(preview.toolbar ? 0.0f : 34.0f, height),
                          ImGuiChildFlags_AutoResizeX | ImGuiChildFlags_AlwaysUseWindowPadding,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
        if (ImGui::SmallButton(preview.toolbar ? "<<" : ">>")) {
            preview.toolbar = !preview.toolbar;
        }
        if (ImGui::IsItemHovered()) {
            tooltip("Show or hide the output preview controls.");
        }
        if (preview.toolbar) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(130.0f);
            if (ImGui::BeginCombo("##view-mode", previewViewModeLabel(preview.mode))) {
                for (const auto mode : {PreviewViewMode::Workspace, PreviewViewMode::OutputFrame,
                                        PreviewViewMode::OutputPreview}) {
                    if (ImGui::Selectable(previewViewModeLabel(mode), mode == preview.mode)) {
                        preview.mode = mode;
                    }
                }
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered()) {
                tooltip(
                    "Workspace -- the world fills the canvas, at the canvas's own shape.\n"
                    "Output Frame -- the world is rendered at the output's shape and placed in the\n"
                    "  canvas. This is the deliverable's framing: same camera, same projection.\n"
                    "Preview -- the same frame with the editor's overlays out of the way.");
            }

            if (preview.showsOutputFrame()) {
                ImGui::SameLine();
                drawPreviewFrameControls(engine);
            } else {
                ImGui::SameLine();
                ImGui::TextDisabled("the canvas's own shape, not the output's");
            }
        }
    }
    ImGui::EndChild();
    // EndChild submits the child as an item, so this is the width the bar actually came out at.
    // Fed back into the placement above on the next frame.
    previewToolbarWidth_ = ImGui::GetItemRectSize().x;
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
}

// The half of the toolbar that only means anything while a frame is on screen. Split out so the
// mode selector above stays readable, not because it is a different concern.
void ControlPanel::drawPreviewFrameControls(app::Engine& engine) {
    app::RenderSettings* out = renderSettings;
    if (out == nullptr) {
        ImGui::TextDisabled("no render settings");
        return;
    }
    ImGui::SetNextItemWidth(120.0f);
    const std::string size = fmt::format("{} x {}  {}", out->width, out->height,
                                         aspectLabel(out->width, out->height));
    if (ImGui::BeginCombo("##output-size", size.c_str(), ImGuiComboFlags_HeightLarge)) {
        static_cast<void>(drawOutputResolutionControls(*out));
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        tooltip("The output resolution, the same setting as in the Render workspace. It belongs to the project, not "
                "the editor.");
    }

    // ---- zoom ----
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110.0f);
    const std::string zoom = zoomLabel(preview.zoom, previewFrame_.fittedScale);
    if (ImGui::BeginCombo("##zoom", zoom.c_str())) {
        if (ImGui::Selectable("Fit", preview.zoom.fit)) {
            preview.zoom.fit = true;
            preview.panX = 0.0f;
            preview.panY = 0.0f;
        }
        for (const float stop : zoomStops()) {
            const std::string label = fmt::format("{:.0f}%", static_cast<double>(stop) * 100.0);
            const bool selected = !preview.zoom.fit && preview.zoom.scale == stop;
            if (ImGui::Selectable(label.c_str(), selected)) {
                preview.zoom.fit = false;
                preview.zoom.scale = stop;
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        tooltip("How large the frame is displayed. 100%% is one output pixel per screen pixel.\n"
                "Zoom does not change the output resolution, the camera or the scene.");
    }

    // ---- preview quality ----
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140.0f);
    if (ImGui::BeginCombo("##quality", previewQualityLabel(preview.quality))) {
        for (const auto q : {PreviewQuality::Half, PreviewQuality::Realtime, PreviewQuality::Native}) {
            if (ImGui::Selectable(previewQualityLabel(q), q == preview.quality)) {
                preview.quality = q;
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        tooltip("How many pixels the frame is rendered at, separate from how large it is shown.\n"
                "Each step is a real render size at the output's aspect ratio.");
    }

    // ---- what is actually happening, said out loud (spec §8.1) ----
    ImGui::SameLine();
    if (previewResizing) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(palette().processing));
        ImGui::TextUnformatted("rebuilding...");
        ImGui::PopStyleColor();
    } else if (previewRender_.width == 0) {
        ImGui::TextDisabled("no frame");
    } else {
        const std::string what = previewRender_.describe(out->width, out->height);
        const bool reduced = !previewRender_.nativeOutput;
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(
                                                 reduced ? palette().warning : palette().success));
        ImGui::TextUnformatted(what.c_str());
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered()) {
            tooltip(
                "What the frame on screen was rendered at.\n\n"
                "The framing matches the final output. Two things this preview cannot show: an offline render may "
                "supersample, and it lifts the distance detail limits that live playback keeps, so a wide shot has "
                "more in it in the final. The Render panel's \"viewport matches the render\" applies those limits here.");
        }
    }
    if (!previewRender_.aspectMatches) {
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(palette().error));
        ImGui::TextUnformatted("framing differs");
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered()) {
            tooltip("The output is larger than this device can allocate, so the preview cannot use the output's exact "
                    "shape and is not showing the final framing. Lower the output resolution to fix it.");
        }
    }

    // ---- the toggles ----
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    ImGui::Checkbox("safe", &preview.guides.safeAreas);
    if (ImGui::IsItemHovered()) {
        tooltip("Title-safe (%.0f%%) and action-safe (%.0f%%) areas (SMPTE ST 2046-1 / EBU R 95). Editor guides only; "
                "they never appear in a render.",
                          static_cast<double>(preview.guides.safe.titleFraction) * 100.0,
                          static_cast<double>(preview.guides.safe.actionFraction) * 100.0);
    }
    ImGui::SameLine();
    ImGui::Checkbox("thirds", &preview.guides.thirds);
    ImGui::SameLine();
    ImGui::Checkbox("centre", &preview.guides.centreCross);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(90.0f);
    if (ImGui::BeginCombo("##outside", outsideFrameName(preview.outside))) {
        for (const auto o : {OutsideFrame::Show, OutsideFrame::Dim, OutsideFrame::Hide}) {
            if (ImGui::Selectable(outsideFrameName(o), o == preview.outside)) {
                preview.outside = o;
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        tooltip("What the canvas outside the frame looks like. Editor only; it never appears in a render.");
    }

    // ---- what the viewport is looking through (ADR-391) -----------------------------------------
    //
    // **The state has to be visible, and leaving it must not be a gesture you have to know about.**
    // The viewport and the film's camera are two things now, and this is the one control that says
    // which of them is on screen. In the canvas toolbar because that is where a person is looking
    // when they wonder why the view will not move -- or why their drag did not stick.
    //
    // Always shown, unlike the free-roam toggle it replaces. That toggle appeared only on projects
    // with more than one camera, which was right when the only thing it could do was stand a
    // director down; it is wrong now, because on a one-camera project the difference between
    // "flying" and "moving the camera this project renders" is exactly what a person needs told.
    if (scene::Composition* comp = engine.composition(); comp != nullptr) {
        ImGui::SameLine();
        const scene::ViewportView view = viewportView;
        const bool film = viewportViewForced || view.showsFilm();
        const scene::ActiveCameraState& live = comp->activeCamera();
        std::string label = "film camera";
        if (!film) {
            if (view.mode == scene::ViewportCamera::Editor) {
                label = "editor view";
            } else if (const scene::CameraRig* rig = comp->cameraDirection().find(view.camera)) {
                label = "through: " + rig->name;
            } else {
                label = "through: (gone)";
            }
        }
        if (!film) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.55f, 0.85f, 0.65f, 1.0f));
        } else if (viewportViewForced) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.85f, 0.75f, 0.45f, 1.0f));
        }
        if (ImGui::SmallButton(label.c_str())) {
            ImGui::OpenPopup("viewport-view");
        }
        if (!film || viewportViewForced) {
            ImGui::PopStyleColor();
        }
        if (ImGui::IsItemHovered()) {
            if (viewportViewForced) {
                tooltip("The canvas is showing the film because %s.\n\nYour choice comes back when it does.",
                        viewportViewNote.empty() ? "something else is watching it"
                                                 : viewportViewNote.c_str());
            } else if (film) {
                tooltip("The canvas is showing '%s', the camera this project renders. Moving the view here MOVES THAT "
                        "CAMERA: this is how a shot is composed, and it sets the Director aside (its cut is kept; "
                        "Resume Director restores it).\n\nClick for the editor's own viewpoint.",
                        live.name.empty() ? "the main camera" : live.name.c_str());
            } else {
                tooltip("The viewport is yours. Fly anywhere: nothing you do here changes the camera, the render or "
                        "the file.\n\nThe film is still on '%s' and renders from it.",
                        live.name.empty() ? "the main camera" : live.name.c_str());
            }
        }
        if (ImGui::BeginPopup("viewport-view")) {
            ImGui::TextDisabled("the canvas shows");
            if (ImGui::MenuItem("Editor viewpoint", nullptr, view.mode == scene::ViewportCamera::Editor)) {
                if (onViewportView) {
                    onViewportView({scene::ViewportCamera::Editor, scene::kNoCamera});
                }
                setStatus("the canvas is the editor's viewpoint -- flying it changes nothing the "
                          "project renders");
            }
            if (ImGui::MenuItem("The film's camera", nullptr, view.showsFilm())) {
                if (onViewportView) {
                    onViewportView({});
                }
                setStatus("the canvas is showing the film's camera");
            }
            ImGui::Separator();
            ImGui::TextDisabled("through a camera");
            for (const scene::CameraRig& rig : comp->cameraDirection().cameras) {
                const bool on = view.mode == scene::ViewportCamera::Through && view.camera == rig.id;
                if (ImGui::MenuItem(rig.name.c_str(), nullptr, on)) {
                    if (onViewportView) {
                        onViewportView({scene::ViewportCamera::Through, rig.id});
                    }
                    setStatus("looking through '" + rig.name + "' -- the film is unchanged");
                }
            }
            ImGui::EndPopup();
        }
    }

    // ---- fullscreen (spec §11) ----
    ImGui::SameLine();
    if (ImGui::SmallButton(preview.fullscreen ? "exit full" : "fullscreen")) {
        setFullscreenPreview(!preview.fullscreen);
    }
    if (ImGui::IsItemHovered()) {
        tooltip("Close the panels and leave the canvas the whole window. Everything that\n"
                          "was open comes back when you leave. Esc also leaves.");
    }
    if (preview.fullscreen && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        setFullscreenPreview(false);
    }

    // ---- which camera (spec §8.1: "Camera/shot indicator") ----
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    ImGui::TextDisabled("%s", previewCameraLabel.c_str());
    if (ImGui::IsItemHovered()) {
        // The old text here said "there is only one camera to look through, so the preview, the
        // viewport and the deliverable cannot be looking through different ones". That stopped
        // being true at ADR-245 (a shot can put an authored rig on screen) and is the opposite of
        // true at ADR-391 (the viewport has its own viewpoint). A tooltip that states an invariant
        // the code has since abandoned is worse than none: it is the sentence somebody reasons from.
        tooltip("Which camera this frame was rendered through: the film's, unless the toolbar shows the editor's own "
                "viewpoint or a pinned camera. A render always uses the film's.");
    }
}

// Fullscreen preview (spec §11): a view-state change inside the existing window, not an OS-level
// mode. That is the least disruptive option and the one consistent with what this editor already
// does -- the canvas already grows when panels close, and this is that gesture with one click and
// a way back. Nothing about the project, the transport or the dock tree is touched, so there is
// nothing to restore beyond the panel set.
void ControlPanel::setFullscreenPreview(bool on) {
    if (on == preview.fullscreen) {
        return;
    }
    if (on) {
        suspendedPanels_.clear();
        for (const EditorPanel& panel : editorPanels()) {
            if (layout_.visible(panel.id)) {
                suspendedPanels_.emplace_back(panel.id);
                layout_.setVisible(panel.id, false);
            }
        }
        // A preview with nothing else on screen wants to be the deliverable's frame and not the
        // canvas's, so entering fullscreen from Workspace arrives in Preview rather than showing
        // the same wrong shape at a larger size.
        if (!preview.showsOutputFrame()) {
            preview.mode = PreviewViewMode::OutputPreview;
        }
    } else {
        for (const std::string& id : suspendedPanels_) {
            layout_.setVisible(id, true);
        }
        suspendedPanels_.clear();
    }
    preview.fullscreen = on;
}

// ---- right-clicking the world (the addendum's section 4) --------------------------------------
//
// The right button over the canvas already means "look around" (`ui::viewportIntent` ->
// `CameraLook`), and that must not change: turning the head is a gesture people use constantly and
// a menu that ate it would be a straight loss. So the same rule the sequencer strip uses applies
// here -- a right press that *travels* is the camera and a right press that does not is a menu --
// and `ui::updateContextClick` is the shared arithmetic that tells them apart. Dear ImGui's own
// `BeginPopupContextWindow` cannot: it opens on the release and measures nothing, so it would open
// a menu at the end of every single look-around.
//
// The menu acts on the current selection rather than on whatever is under the pointer, and that is
// a limitation worth naming: resolving "what is under the cursor" is a GPU readback that this
// application deliberately performs only on a left click (`Application::serviceViewportPick`), and
// doing one on a right press would put a blocking round trip on a gesture that is usually the
// camera. Right-clicking with nothing selected therefore offers the scene-level items -- paste,
// select all, undo -- which is the honest menu for "you have not told me which object".
void ControlPanel::drawCanvasContextMenu(app::Engine& engine, const CanvasRect& rect) {
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool over = rect.hovered && rect.contains(mouse.x, mouse.y);
    const bool wants = updateContextClick(canvasContextClick_,
                                          over && ImGui::IsMouseClicked(ImGuiMouseButton_Right),
                                          ImGui::IsMouseReleased(ImGuiMouseButton_Right), mouse.x,
                                          mouse.y);
    if (wants) {
        ImGui::OpenPopup("canvas-context");
    }
    if (ContextMenu menu("canvas-context", false); menu) {
        static_cast<void>(worldObjectMenuBody(engine, editor, {},
                                              WorldMenuHost{.frameSelection =
                                                                &editPanel.frameSelectionRequested}));
    }
}

// ---- the canvas says what the world is doing (the brief's section 4) ---------------------------
//
// Drawn here rather than inside `ui::drawViewportOverlay`, and the distinction matters: the overlay
// is what `tools/avgen_overlay_shot` rasterises headlessly, and it is the one ImGui surface in this
// application whose output is compared byte for byte. An indicator that animates off a wall clock
// belongs nowhere near it. This draws into the canvas *window's* draw list, which only ever reaches
// the window's own swapchain image.
void ControlPanel::drawCanvasActivity(app::Engine& engine, const CanvasRect& rect) {
    const char* stage = nullptr;
    float fraction = -1.0f;
    std::string scratch;

    // A load outranks everything: it is the only one of these that owns the main thread, so
    // nothing else can be running while it is.
    if (loading.active) {
        scratch = loading.text();
        stage = scratch.c_str();
    } else if (jobs != nullptr) {
        // A world-generation job. `progressKnown` is the job system's own honesty flag (ADR-064):
        // a stage that never measured itself leaves it false and gets no bar, only its name.
        for (const app::JobStatus& job : jobs->statuses()) {
            if (app::jobStateIsTerminal(job.state)) {
                continue;
            }
            scratch = job.stageName.empty() ? job.name : fmt::format("{} -- {}", job.name, job.stageName);
            stage = scratch.c_str();
            fraction = job.progressKnown ? job.progress : -1.0f;
            break;
        }
    }
    if (stage == nullptr && sequence.analyzing()) {
        stage = "Analyzing the song";
    }
    if (stage == nullptr) {
        // Geometry deliberately a few frames behind a slider (ADR-084). Its consequences section
        // ends "`proceduralsAwaitingRebuild()` exists so the editor can say so; nothing shows it
        // yet, and it should." This is that.
        if (const scene::Composition* comp = engine.composition(); comp != nullptr) {
            if (const std::size_t waiting = comp->proceduralsAwaitingRebuild(); waiting > 0) {
                scratch = waiting == 1 ? std::string("Updating geometry")
                                       : fmt::format("Updating geometry ({} objects)", waiting);
                stage = scratch.c_str();
            }
        }
    }
    if (stage == nullptr && environmentBehind) {
        // The same rule for the same reason, one subsystem along (ADR-233): the sky and everything
        // it lights are a few frames behind the slider, and the alternative to saying so is a
        // picture that quietly disagrees with the numbers in the panel.
        stage = "Updating the sky";
    }

    // A load is shown the instant it is known, with no threshold: the host only sets the flag on
    // the frame before it blocks, so a fade would mean showing nothing at all on the one frame
    // that gets presented. Everything else earns the indicator by lasting.
    ProcessingHint hint;
    if (loading.active) {
        hint.visible = true;
        hint.opacity = 1.0f;
        processing_.busyForMs = 0.0;
    } else {
        hint = processing_.advance(stage != nullptr,
                                   static_cast<double>(ImGui::GetIO().DeltaTime) * 1000.0);
    }
    if (!hint.visible) {
        return;
    }
    drawProcessingIndicator(ImGui::GetWindowDrawList(), ImVec2(rect.x, rect.y),
                            ImVec2(rect.x + rect.width, rect.y + rect.height), hint.opacity, stage,
                            fraction, ImGui::GetTime());
}

void ControlPanel::drawEditWindow(app::Engine& engine) {
    editPanel.draw(engine, editor, worldBuilder.library());
}

void ControlPanel::drawWorldWindow(app::Engine& engine) {
    // A capture hook, for photographing the Inspector headlessly (`--capture-ui`), which has no way
    // to click an Overview row: `AVGEN_CAPTURE_WORLD_INSPECTOR` = `environment`, `camera` or
    // `node:<name>` pins the World panel's selection to that, brings the Inspector tab to the front
    // and scrolls it to the Effects section, every frame. Unset -- which is always, outside a capture -- it does nothing.
    static const char* const pinned = std::getenv("AVGEN_CAPTURE_WORLD_INSPECTOR");
    ImGuiTabItemFlags inspectorFlags = ImGuiTabItemFlags_None;
    if (pinned != nullptr && pinned[0] != '\0') {
        const std::string_view want(pinned);
        if (want == "environment") {
            world.select(WorldSelection{WorldSelection::Kind::Environment, ""});
        } else if (want == "camera") {
            world.select(WorldSelection{WorldSelection::Kind::Camera, ""});
        } else if (want.starts_with("node:") && world.selection().name != want.substr(5)) {
            world.select(WorldSelection{WorldSelection::Kind::Node, std::string(want.substr(5))});
        }
        inspectorFlags = ImGuiTabItemFlags_SetSelected;
        world.scrollToEffects = true;
    }
    world.drawLayerSelector();
    if (ImGui::BeginTabBar("world")) {
        if (ImGui::BeginTabItem("Overview")) {
            world.drawOverview(engine);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Inspector", nullptr, inspectorFlags)) {
            world.drawInspector(engine, &editor.history());
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("States")) {
            world.drawStates(engine);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Direction")) {
            world.drawDirector(engine);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Scenarios")) {
            world.drawScenarios(engine);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Macros")) {
            world.drawMacros(engine);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Debug")) {
            world.drawDebugOptions(engine, &editor);
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
}

void ControlPanel::drawModulation(app::Engine& engine) {
    helpHeader("modulation/overview");

    if (ImGui::BeginTabBar("modtabs")) {
        const ImGuiTabItemFlags routesFlags = routesTabWanted_ ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
        routesTabWanted_ = false;
        if (ImGui::BeginTabItem("Routes", nullptr, routesFlags)) {
            drawRoutesTab(engine);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Sources")) {
            drawSourcesTab(engine);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Presets")) {
            drawPresetsTab(engine);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Shaders")) {
            drawShadersTab(engine);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Scene")) {
            drawSceneTab(engine);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Timeline")) {
            drawTimelineTab(engine);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Control")) {
            drawControlTab(engine);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Outputs")) {
            drawOutputsTab(engine);
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
}

void ControlPanel::drawRoutesTab(app::Engine& engine) {
    using namespace params;
    auto& bus = engine.signals();
    auto& paramSet = engine.params();
    auto& modulator = engine.modulator();

    // Every route's amount is multiplied by this (it was the Control panel's Response block; the routes themselves
    // are Edit's Modulation tab). A session-wide scale, not saved with the project.
    ImGui::SetNextItemWidth(itemWidthForLabel("Master gain"));
    ImGui::SliderFloat("Master gain", &modulator.masterGain, 0.0f, 3.0f);
    ImGui::Separator();

    // ADR-2980: each edit made here is one history entry. The routes as they are at the start of a press are what an
    // undo puts back; the entry is pushed when the drag is released or the click or choice lands (`end`, below).
    const double now = ImGui::GetTime();
    routeRemove_.tick(now);
    // Only a gesture on this list is one: a press over its window, or one of its own widgets active. A press or a text
    // field anywhere else (the chat composer stays active after Send) must not open an entry, or the routes an agent
    // adds meanwhile -- already in its request's entry -- would be pushed again as the person's "Edit routes".
    // A combo's or a menu's popup counts as the list's own: it is opened from it (its parent chain leads back).
    const ImGuiWindow* list = ImGui::GetCurrentWindow()->RootWindow;
    const ImGuiContext& gui = *ImGui::GetCurrentContext();
    const auto ofList = [list](const ImGuiWindow* w) {
        for (int depth = 0; w != nullptr && depth < 16; ++depth, w = w->ParentWindow) {
            if (w->RootWindow == list) {
                return true;
            }
        }
        return false;
    };
    const bool activeHere = gui.ActiveId != 0 && ofList(gui.ActiveIdWindow);
    const bool pointerPressed = ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ofList(gui.HoveredWindow);
    const bool inputHeld = activeHere || (pointerPressed && ImGui::IsMouseDown(ImGuiMouseButton_Left));
    routeEdits_.begin(modulator.routes(), pointerPressed, inputHeld);
    const auto recordStructural = [&](std::string label, std::vector<ModRoute> before) {
        if (edits != nullptr) {
            edits->history().push(routeEditCommand(std::move(label), std::move(before), modulator.routes(), engine.timeline()));
        }
        routeEdits_.reset();
    };
    // The path filter: set when Studio opens this list at a route (a route badge, Go to, Create's Reactivity rows).
    if (!routesFilterPath_.empty()) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(routesFilterTitle(routesFilterPath_).c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("Show all")) {
            routesFilterPath_.clear();
        }
        ImGui::SameLine();
        std::size_t matching = 0;
        for (const ModRoute& r : modulator.routes()) {
            matching += r.target == routesFilterPath_ ? 1 : 0;
        }
        ImGui::TextDisabled("%s", routesCountText(matching, modulator.routes().size()).c_str());
        ImGui::Separator();
    }

    // ---- add route ----
    // The picker shows each signal's name with what it is beside it (`ui::routeSourceItem`: "kick",
    // "density", "section change"...); the route stores the name.
    std::vector<const char*> signalNames;
    signalNames.reserve(bus.size());
    for (const auto& info : bus.infos()) {
        signalNames.push_back(info.name.c_str());
    }
    const std::vector<std::string> sourceItems = ui::routeSourceItems(bus);
    std::vector<const char*> sourceLabels;
    sourceLabels.reserve(sourceItems.size());
    for (const std::string& item : sourceItems) {
        sourceLabels.push_back(item.c_str());
    }
    std::vector<const char*> targetNames;
    for (const auto* p : paramSet.ordered()) {
        if (p->flags().modulatable) {
            targetNames.push_back(p->path().c_str());
        }
    }
    // Alphabetical, not registration order. This list is every modulatable parameter in the project
    // -- over three thousand on Glowmere Valley 2 -- and registration order is an implementation
    // detail of who called `add` first, so a person hunting for `fx/cosmic-vortex/density` had no
    // way to predict where it sat. Sorted, the prefix groups everything that belongs together and
    // the combo's own type-ahead starts working, because ImGui matches against consecutive entries.
    //
    // `newRouteTarget_` is an index into this vector, so the ordering has to be the same every
    // frame or the selection would drift under the cursor. Sorting by the path is deterministic and
    // the paths are unique (a `ParameterSet` is keyed by them), so there are no ties to break.
    std::sort(targetNames.begin(), targetNames.end(),
              [](const char* a, const char* b) { return std::string_view(a) < std::string_view(b); });
    newRouteSource_ = std::clamp(newRouteSource_, 0, std::max(0, static_cast<int>(signalNames.size()) - 1));
    newRouteTarget_ = std::clamp(newRouteTarget_, 0, std::max(0, static_cast<int>(targetNames.size()) - 1));
    ImGui::SetNextItemWidth(260);
    ImGui::Combo("##src", &newRouteSource_, sourceLabels.data(), static_cast<int>(sourceLabels.size()));
    ImGui::SameLine();
    ImGui::TextUnformatted("->");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(200);
    ImGui::Combo("##dst", &newRouteTarget_, targetNames.data(), static_cast<int>(targetNames.size()));
    ImGui::SameLine();
    if (ImGui::Button("Add route") && !signalNames.empty() && !targetNames.empty()) {
        ModRoute r;
        r.source = signalNames[static_cast<std::size_t>(newRouteSource_)];
        r.target = targetNames[static_cast<std::size_t>(newRouteTarget_)];
        r.amount = 1.0f;
        r.chain.attackMs = 20.0f;
        r.chain.decayMs = 200.0f;
        std::vector<ModRoute> before = modulator.routes();
        modulator.addRoute(r);
        engine.rebind();
        recordStructural("Add route " + routeTitle(r), std::move(before));
    }
    ImGui::Separator();

    // ---- route list ----
    static const char* ops[] = {"add", "multiply", "replace", "min", "max"};
    static const char* curves[] = {"linear", "power", "log", "exp", "scurve"};
    static const char* envelopes[] = {"none", "peak hold", "linear fall"};
    auto& routes = modulator.routes();
    // ADR-902: each route's liveness verdict, shown beside its header the way "[ignored]" is shown
    // beside an inert parameter. A route that changed is re-checked at once; every route is re-checked
    // about once a second besides, because a rule also reads the scene. ADR-1802: that refresh is a
    // slice of rows per frame (`LivenessSweep`), not every route in one frame.
    {
        const auto& registry = liveness::Registry::standard();
        std::optional<scene::SceneLivenessFacts> facts; // built only on a frame that checks something
        const auto check = [&](std::size_t i) {
            if (!facts) {
                facts.emplace(engine.livenessInputs());
            }
            auto findings = registry.checkRoute(routes[i], *facts);
            findings.insert(findings.end(), routeLivenessSet_.routes[i].begin(), routeLivenessSet_.routes[i].end());
            routeLiveness_[i] = RouteLivenessRow{routeSignature(routes[i]), routeBadge(findings)};
        };
        if (routeLiveness_.size() != routes.size()) { // a load, an add, a delete: everything, now
            routeLivenessSet_ = registry.checkSet(routes, engine.timeline().tracks());
            routeLiveness_.assign(routes.size(), RouteLivenessRow{});
            for (std::size_t i = 0; i < routes.size(); ++i) {
                check(i);
            }
            routeLivenessSweep_ = LivenessSweep{};
        } else {
            std::vector<std::size_t> changed;
            for (std::size_t i = 0; i < routes.size(); ++i) {
                if (routeLiveness_[i].signature != routeSignature(routes[i])) {
                    changed.push_back(i);
                }
            }
            const LivenessSweep::Slice slice = routeLivenessSweep_.next(routes.size());
            // The set rules (a later Replace on the same target) read every route and the tracks: re-judged when a
            // route changed and once per sweep.
            if (!changed.empty() || slice.completesSweep) {
                routeLivenessSet_ = registry.checkSet(routes, engine.timeline().tracks());
            }
            for (const std::size_t i : changed) {
                check(i);
            }
            for (std::size_t k = 0; k < slice.count; ++k) {
                check((slice.first + k) % routes.size());
            }
        }
    }
    // The depth combo's entries, built once per draw and shared by every route (the bus's names, sorted). Rebuilding
    // and sorting them for each route cost Talking Heads' ~1,200 routes x ~200 signals some 30 ms of UI a frame and
    // took its live run off its deadline; a route whose depth source the bus does not carry builds its own list.
    const std::vector<std::string> sharedDepthChoices = depthSourceChoices(bus);
    std::vector<const char*> sharedDepthLabels;
    sharedDepthLabels.reserve(sharedDepthChoices.size());
    for (const std::string& c : sharedDepthChoices) {
        sharedDepthLabels.push_back(c.c_str());
    }
    // ADR-1802: a row scrolled out of view is a spacer of the height it had when last drawn. Every row is an open
    // tree of ten-odd widgets, and drawing all of Talking Heads' 1,306 of them was about 4 ms of every live frame.
    if (routeRowHeights_.size() != routes.size()) {
        routeRowHeights_.assign(routes.size(), 0.0f);
    }
    const float rowSpacing = ImGui::GetStyle().ItemSpacing.y;
    int removeIndex = -1;
    int copyIndex = -1;
    if (!routesFilterPath_.empty() && std::none_of(routes.begin(), routes.end(), [&](const ModRoute& r) {
            return r.target == routesFilterPath_;
        })) {
        ImGui::TextDisabled("No routes");
    }
    for (std::size_t i = 0; i < routes.size(); ++i) {
        auto& route = routes[i];
        if (!routesFilterPath_.empty() && route.target != routesFilterPath_) {
            continue;
        }
        // A click on a route in the World panel's Influences list lands here (ADR-211): open it,
        // scroll it into view and mark it, then clear the request so it fires once. Matched on
        // (source, target) rather than an index, because both panels redraw from the same live list
        // and an index is stale the moment a route above it is deleted.
        const bool focused = world.wantsRouteFocus() &&
                             (world.focusRouteSource.empty() || route.source == world.focusRouteSource) &&
                             route.target == world.focusRouteTarget;
        if (const float h = routeRowHeights_[i]; !focused && h > 0.0f && !ImGui::IsRectVisible(ImVec2(1.0f, h))) {
            ImGui::Dummy(ImVec2(1.0f, h));
            continue;
        }
        const float rowTop = ImGui::GetCursorPosY();
        ImGui::PushID(static_cast<int>(i));
        const std::string header = route.source + " -> " + route.target;
        if (focused) {
            ImGui::SetNextItemOpen(true);
            world.focusRouteSource.clear();
            world.focusRouteTarget.clear();
        }
        if (focused) {
            // The accent the rest of this UI uses for "this is the thing you asked for".
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.78f, 0.35f, 1.0f));
        }
        const bool open = ImGui::TreeNodeEx(header.c_str(), ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_AllowOverlap);
        if (ImGui::IsItemHovered()) {
            // What the source is, in words, for a route whose name alone does not say it.
            if (const auto id = bus.find(route.source); id && !bus.info(*id).label.empty()) {
                ImGui::SetTooltip("%s: %s", route.source.c_str(), bus.info(*id).label.c_str());
            }
        }
        if (focused) {
            ImGui::PopStyleColor();
            // After the item, so the scroll target is the row that was just laid out.
            ImGui::SetScrollHereY(0.35f);
        }
        if (i < routeLiveness_.size() && routeLiveness_[i].badge.show) {
            const RouteBadge& badge = routeLiveness_[i].badge;
            ImGui::SameLine();
            ImGui::TextColored(badge.dead ? ImVec4(1.0f, 0.45f, 0.4f, 1.0f) : ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "%s",
                               badge.text.c_str());
            if (ImGui::IsItemHovered()) {
                tooltipUnformatted(badge.tooltip.c_str());
            }
        }
        // ADR-924: which Director plan item made this route, and why (the plan's reason on hover).
        if (const RoutePlanNote note = routePlanNote(route, engine.directingPlans()); note.show) {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.55f, 0.78f, 1.0f, 1.0f), "%s", note.text.c_str());
            if (ImGui::IsItemHovered()) {
                tooltipUnformatted(note.tooltip.c_str());
            }
        }
        ImGui::SameLine(ImGui::GetContentRegionAvail().x - 190);
        ImGui::Checkbox("##on", &route.enabled);
        ImGui::SameLine();
        if (ImGui::SmallButton("Copy")) {
            copyIndex = static_cast<int>(i);
        }
        ImGui::SameLine();
        // Two clicks: the first arms, the second removes. It disarms when the pointer leaves the button or after a
        // few seconds.
        const std::uint64_t identity = routeSignature(route);
        const bool removeArmed = routeRemove_.armedFor(i, identity);
        if (ImGui::SmallButton(removeArmed ? "Remove?###remove" : "Remove###remove")) {
            if (routeRemove_.click(i, identity, now)) {
                removeIndex = static_cast<int>(i);
            }
        }
        if (removeArmed && !ImGui::IsItemHovered()) {
            routeRemove_.pointerLeft();
        }
        if (open) {
            route.amount = sanitiseFinite(route.amount);
            const auto [lo, hi] = routeAmountBounds(route);
            ImGui::SliderFloat("amount", &route.amount, lo, hi);
            ImGui::SameLine();
            ImGui::TextDisabled("= %+.3f", static_cast<double>(route.lastOutput));
            int op = static_cast<int>(route.op);
            ImGui::SetNextItemWidth(110);
            if (ImGui::Combo("op", &op, ops, 5)) {
                route.op = static_cast<ModOp>(op);
                engine.rebind();
            }
            ImGui::SameLine();
            bool bipolar = route.polarity == Polarity::Bipolar;
            if (ImGui::Checkbox("bipolar", &bipolar)) {
                route.polarity = bipolar ? Polarity::Bipolar : Polarity::Unipolar;
            }
            ImGui::SetNextItemWidth(140);
            ImGui::SliderFloat("attack ms", &route.chain.attackMs, 0.0f, 2000.0f, "%.0f", ImGuiSliderFlags_Logarithmic);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(140);
            ImGui::SliderFloat("decay ms", &route.chain.decayMs, 0.0f, 5000.0f, "%.0f", ImGuiSliderFlags_Logarithmic);
            // ADR-1182: the normalise stage.
            ImGui::SetNextItemWidth(140);
            ImGui::SliderFloat("normalise s", &route.chain.normalizeSeconds, 0.0f, 120.0f, "%.1f");
            if (ImGui::IsItemHovered()) {
                tooltipUnformatted("Divide the signal by its own running peak, which falls back over this many "
                                   "seconds: a quieter section is heard relative to the loud one before it. 0 = off.");
            }
            // ADR-1041 / ADR-1161: the integrate stage and its bounds (a rate becomes a position; a bounded one
            // saturates and recovers at once -- a charge, a dose).
            ImGui::Checkbox("integrate", &route.chain.integrate);
            if (ImGui::IsItemHovered()) {
                tooltipUnformatted("The route outputs the running integral of the chain's value over time: a rate "
                                   "becomes a position. Bounded, it saturates at a bound and turns back as soon as "
                                   "the rate changes sign.");
            }
            if (route.chain.integrate) {
                bool bounded = std::isfinite(route.chain.integrateMin) || std::isfinite(route.chain.integrateMax);
                ImGui::SameLine();
                if (ImGui::Checkbox("bounded", &bounded)) {
                    route.chain.integrateMin = bounded ? 0.0f : -std::numeric_limits<float>::infinity();
                    route.chain.integrateMax = bounded ? 1.0f : std::numeric_limits<float>::infinity();
                }
                if (bounded) {
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(160);
                    float bounds[2] = {route.chain.integrateMin, route.chain.integrateMax};
                    if (ImGui::DragFloat2("min/max", bounds, 0.01f)) {
                        route.chain.integrateMin = std::min(bounds[0], bounds[1]);
                        route.chain.integrateMax = std::max(bounds[0], bounds[1]);
                    }
                }
            }
            // ADR-900: the delay stage and the depth source.
            ImGui::SetNextItemWidth(140);
            ImGui::SliderFloat("delay ms", &route.chain.delayMs, 0.0f, ProcessorChain::kMaxDelayMs, "%.0f",
                               ImGuiSliderFlags_Logarithmic);
            if (ImGui::IsItemHovered()) {
                tooltipUnformatted("The route reads its source as it was this long ago -- a stagger or an echo. "
                                   "An event arrives whole, on the first frame at or after its delayed instant.");
            }
            ImGui::SameLine();
            {
                const bool onBus = route.depthSource.empty() ||
                                   std::binary_search(sharedDepthChoices.begin() + 1, sharedDepthChoices.end(),
                                                      route.depthSource);
                std::vector<std::string> ownChoices;
                std::vector<const char*> ownLabels;
                if (!onBus) {
                    ownChoices = depthSourceChoices(bus, route.depthSource);
                    ownLabels.reserve(ownChoices.size());
                    for (const std::string& c : ownChoices) {
                        ownLabels.push_back(c.c_str());
                    }
                }
                const std::vector<std::string>& choices = onBus ? sharedDepthChoices : ownChoices;
                const std::vector<const char*>& labels = onBus ? sharedDepthLabels : ownLabels;
                int depth = depthSourceIndex(choices, route.depthSource);
                ImGui::SetNextItemWidth(170);
                if (ImGui::Combo("depth", &depth, labels.data(), static_cast<int>(labels.size()))) {
                    route.depthSource = depth == 0 ? std::string() : choices[static_cast<std::size_t>(depth)];
                    engine.rebind(); // the depth signal is resolved at bind
                }
                if (ImGui::IsItemHovered()) {
                    tooltipUnformatted("A signal that scales how far the route moves its target: depth = min + "
                                       "(max - min) x signal. (none) is full depth, always.");
                }
            }
            if (!route.depthSource.empty()) {
                ImGui::SetNextItemWidth(100);
                ImGui::SliderFloat("depth min", &route.depthMin, -1.0f, 2.0f);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(100);
                ImGui::SliderFloat("depth max", &route.depthMax, -1.0f, 2.0f);
            }
            int curve = static_cast<int>(route.chain.curve);
            ImGui::SetNextItemWidth(110);
            if (ImGui::Combo("curve", &curve, curves, 5)) {
                route.chain.curve = static_cast<CurveType>(curve);
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(100);
            ImGui::SliderFloat("k", &route.chain.curveAmount, 0.1f, 5.0f);
            int env = static_cast<int>(route.chain.envelope);
            ImGui::SetNextItemWidth(110);
            if (ImGui::Combo("envelope", &env, envelopes, 3)) {
                route.chain.envelope = static_cast<EnvelopeMode>(env);
            }
            if (route.chain.envelope != EnvelopeMode::None) {
                ImGui::SameLine();
                ImGui::SetNextItemWidth(100);
                ImGui::SliderFloat("fall/s", &route.chain.envelopeFallPerSecond, 0.1f, 20.0f);
            }
            ImGui::TreePop();
        }
        ImGui::PopID();
        routeRowHeights_[i] = std::max(1.0f, ImGui::GetCursorPosY() - rowTop - rowSpacing);
    }
    if (copyIndex >= 0) {
        std::vector<ModRoute> before = routes;
        const std::size_t at = static_cast<std::size_t>(copyIndex);
        ModRoute twin = twinOf(routes[at]);
        routes.insert(routes.begin() + static_cast<std::ptrdiff_t>(at) + 1, std::move(twin));
        routeRowHeights_.clear();
        engine.rebind();
        recordStructural("Copy route " + routeTitle(routes[at]), std::move(before));
    }
    if (removeIndex >= 0) {
        std::vector<ModRoute> before = routes;
        const std::string title = routeTitle(routes[static_cast<std::size_t>(removeIndex)]);
        routes.erase(routes.begin() + removeIndex);
        routeRowHeights_.clear(); // the rows below moved up: measure them again
        engine.rebind();
        recordStructural("Remove route " + title, std::move(before));
    }
    // The widgets above changed routes in place: a finished drag, click or choice is one history entry.
    const bool stillHere = gui.ActiveId != 0 && ofList(gui.ActiveIdWindow);
    if (auto edit = routeEdits_.end(routes, ImGui::IsMouseDown(ImGuiMouseButton_Left) || stillHere)) {
        if (edits != nullptr) {
            edits->history().push(routeEditCommand(std::move(edit->label), std::move(edit->before), std::move(edit->after),
                                                   engine.timeline()));
        }
    }
}

void ControlPanel::drawSourcesTab(app::Engine& engine) {
    static const char* kinds[] = {"lfo", "envelope", "noise", "random", "timeline", "macro"};
    ImGui::SetNextItemWidth(110);
    ImGui::Combo("##kind", &newSourceKind_, kinds, 6);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140);
    ImGui::InputText("##name", newSourceName_, sizeof(newSourceName_));
    ImGui::SameLine();
    if (ImGui::Button("Add source")) {
        engine.addSource(kinds[newSourceKind_], newSourceName_[0] ? newSourceName_ : "source");
    }
    ImGui::Separator();
    auto& bus = engine.signals();
    std::string removeKind;
    std::string removeName;
    bool reattach = false;
    for (const auto& source : engine.sources().sources()) {
        ImGui::PushID(source.get());
        const std::string header = source->kind() + " " + source->name();
        const bool open = ImGui::TreeNodeEx(header.c_str(), ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_AllowOverlap);
        ImGui::SameLine(ImGui::GetContentRegionAvail().x - 24);
        if (ImGui::SmallButton("x")) {
            removeKind = source->kind();
            removeName = source->name();
        }
        if (open) {
            for (const auto& out : source->outputs()) {
                if (auto id = bus.find(out)) {
                    ImGui::ProgressBar(std::clamp(bus.value(*id), 0.0f, 1.0f), ImVec2(160, 0), out.c_str());
                }
            }
            if (source->kind() == "lfo") {
                auto* lfo = dynamic_cast<signals::LfoSource*>(source.get());
                int shape = static_cast<int>(lfo->shape());
                static const char* shapes[] = {"sine", "triangle", "saw", "square", "sample&hold"};
                ImGui::SetNextItemWidth(140);
                if (ImGui::Combo("shape", &shape, shapes, 5)) {
                    lfo->setShape(static_cast<signals::LfoShape>(shape));
                }
            }
            if (source->kind() == "timeline") {
                // ADR-900: a timeline's keys are a curve, or each positive key is a hit -- a one-frame
                // event an envelope source can be triggered by and no frame rate can miss.
                auto* timeline = dynamic_cast<signals::TimelineSource*>(source.get());
                int mode = static_cast<int>(timeline->mode());
                static const char* modes[] = {"values (a curve)", "events (each key > 0 a hit)"};
                ImGui::SetNextItemWidth(200);
                if (ImGui::Combo("keys are", &mode, modes, 2)) {
                    timeline->setMode(static_cast<signals::TimelineMode>(mode));
                    reattach = true; // the bus learns the output is (or is no longer) an event
                }
                ImGui::SameLine();
                ImGui::TextDisabled("%zu keys", timeline->keys().size());
            }
            ImGui::TextDisabled("settings: Parameters window, group 'sources'");
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    if (reattach) {
        engine.sources().attach(bus, engine.params());
        engine.rebind();
    }
    if (!removeName.empty()) {
        engine.removeSource(removeKind, removeName);
    }
}

void ControlPanel::drawPresetsTab(app::Engine& engine) {
    ImGui::SetNextItemWidth(200);
    ImGui::InputText("##preset", presetName_, sizeof(presetName_));
    ImGui::SameLine();
    if (ImGui::Button("Store")) {
        engine.storePreset(presetName_[0] ? presetName_ : "preset");
    }
    ImGui::Separator();
    auto& bank = engine.presets();
    std::string removeName;
    std::vector<const char*> names;
    for (const auto& preset : bank.presets()) {
        names.push_back(preset.name.c_str());
    }
    for (const auto& preset : bank.presets()) {
        ImGui::PushID(preset.name.c_str());
        if (ImGui::Button("Recall") && !engine.recallPreset(preset.name)) {
            status_ = "preset not found: " + preset.name;
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("x")) {
            removeName = preset.name;
        }
        ImGui::SameLine();
        ImGui::Text("%s (%zu values)", preset.name.c_str(), preset.values.size());
        ImGui::PopID();
    }
    if (!removeName.empty()) {
        bank.remove(removeName);
    }
    if (names.size() >= 2) {
        ImGui::Separator();
        ImGui::TextUnformatted("Morph");
        morphA_ = std::clamp(morphA_, 0, static_cast<int>(names.size()) - 1);
        morphB_ = std::clamp(morphB_, 0, static_cast<int>(names.size()) - 1);
        ImGui::SetNextItemWidth(140);
        ImGui::Combo("A", &morphA_, names.data(), static_cast<int>(names.size()));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(140);
        ImGui::Combo("B", &morphB_, names.data(), static_cast<int>(names.size()));
        ImGui::SetNextItemWidth(-1);
        if (ImGui::SliderFloat("##morph", &morphT_, 0.0f, 1.0f, "A %.2f B")) {
            engine.morphPresets(names[static_cast<std::size_t>(morphA_)], names[static_cast<std::size_t>(morphB_)], morphT_);
        }
    }
}

void ControlPanel::drawAnalysis(app::Engine& engine) {
    helpHeader("audio/analysis");

    const auto& frame = engine.latestFrame();
    const bool have = engine.hasFrame();

    // Band history ring
    for (std::size_t b = 0; b < 5; ++b) {
        if (bandHistory_[b].size() != kBandHistory) {
            bandHistory_[b].assign(kBandHistory, 0.0f);
        }
        bandHistory_[b][bandHistoryHead_] = have && b < frame.bandCount ? frame.bands[b] : 0.0f;
    }
    bandHistoryHead_ = (bandHistoryHead_ + 1) % kBandHistory;
    onsetFlash_ = have && frame.onset ? 1.0f : onsetFlash_ * 0.85f;

    const auto d = [have](float v) { return have ? static_cast<double>(v) : 0.0; };
    ImGui::Text("rms %.3f  peak %.3f  centroid %.0f Hz  flux %.3f  onset %.2f", d(frame.rms), d(frame.peak),
                d(frame.centroidHz), d(frame.flux), d(frame.onsetStrength));
    ImGui::SameLine();
    ImGui::ColorButton("##onset", ImVec4(onsetFlash_, onsetFlash_ * 0.5f, 0.1f, 1.0f), ImGuiColorEditFlags_NoTooltip,
                       ImVec2(18, 18));

    // Bands
    if (ImPlot::BeginPlot("Bands", ImVec2(-1, 140), ImPlotFlags_NoLegend | ImPlotFlags_NoMenus)) {
        ImPlot::SetupAxes(nullptr, nullptr, ImPlotAxisFlags_NoDecorations, ImPlotAxisFlags_Lock);
        ImPlot::SetupAxesLimits(-0.5, 4.5, 0.0, 1.0, ImPlotCond_Always);
        float values[5] = {};
        for (std::size_t b = 0; b < 5; ++b) {
            values[b] = have && b < frame.bandCount ? frame.bands[b] : 0.0f;
        }
        ImPlot::PlotBars("bands", values, 5, 0.7);
        ImPlot::EndPlot();
    }
    ImGui::Text("bass %.2f  lowMid %.2f  mid %.2f  highMid %.2f  treble %.2f", d(frame.bands[0]), d(frame.bands[1]),
                d(frame.bands[2]), d(frame.bands[3]), d(frame.bands[4]));

    // Band history
    if (ImPlot::BeginPlot("Band history", ImVec2(-1, 140), ImPlotFlags_NoMenus)) {
        ImPlot::SetupAxes(nullptr, nullptr, ImPlotAxisFlags_NoDecorations, ImPlotAxisFlags_Lock);
        ImPlot::SetupAxesLimits(0, static_cast<double>(kBandHistory), 0.0, 1.05, ImPlotCond_Always);
        plotY_.resize(kBandHistory);
        for (std::size_t b = 0; b < 5; ++b) {
            for (std::size_t i = 0; i < kBandHistory; ++i) {
                plotY_[i] = bandHistory_[b][(bandHistoryHead_ + i) % kBandHistory];
            }
            ImPlot::PlotLine(bandName(b), plotY_.data(), static_cast<int>(kBandHistory));
        }
        ImPlot::EndPlot();
    }

    // Spectrum
    if (ImPlot::BeginPlot("Spectrum", ImVec2(-1, 160), ImPlotFlags_NoLegend | ImPlotFlags_NoMenus)) {
        ImPlot::SetupAxes("Hz", nullptr, ImPlotAxisFlags_None, ImPlotAxisFlags_Lock);
        ImPlot::SetupAxisScale(ImAxis_X1, ImPlotScale_Log10);
        const auto& cfg = engine.analyzerConfig();
        const double nyquist = cfg.sampleRate / 2.0;
        ImPlot::SetupAxesLimits(20.0, nyquist, 0.0, 1.0, ImPlotCond_Always);
        if (have && !frame.spectrum.empty()) {
            const std::size_t bins = frame.spectrum.size();
            plotX_.resize(bins);
            plotY_.resize(bins);
            for (std::size_t i = 0; i < bins; ++i) {
                plotX_[i] = static_cast<float>(i) * static_cast<float>(cfg.sampleRate) / static_cast<float>(cfg.windowSize);
                plotY_[i] = frame.spectrum[i];
            }
            ImPlot::PlotShaded("spectrum", plotX_.data() + 1, plotY_.data() + 1, static_cast<int>(bins - 1), 0.0);
            ImPlot::PlotLine("spectrum", plotX_.data() + 1, plotY_.data() + 1, static_cast<int>(bins - 1));
        }
        ImPlot::EndPlot();
    }

    drawSonic(engine);

    // Waveform: a window of the decoded file around the play-head.
    if (ImPlot::BeginPlot("Waveform", ImVec2(-1, 120), ImPlotFlags_NoLegend | ImPlotFlags_NoMenus)) {
        ImPlot::SetupAxes(nullptr, nullptr, ImPlotAxisFlags_NoDecorations, ImPlotAxisFlags_Lock);
        constexpr int kPoints = 1024;
        ImPlot::SetupAxesLimits(0, kPoints, -1.0, 1.0, ImPlotCond_Always);
        if (auto file = engine.audioFile()) {
            const auto mono = file->mono();
            const double centre = engine.positionSeconds() * file->sampleRate();
            const double span = file->sampleRate() * 0.2; // 200 ms window
            waveform_.resize(kPoints);
            for (int i = 0; i < kPoints; ++i) {
                const double t = centre - span * 0.5 + span * static_cast<double>(i) / kPoints;
                const auto idx = static_cast<long long>(t);
                waveform_[static_cast<std::size_t>(i)] =
                    idx >= 0 && idx < static_cast<long long>(mono.size()) ? mono[static_cast<std::size_t>(idx)] : 0.0f;
            }
            ImPlot::PlotLine("wave", waveform_.data(), kPoints);
        }
        ImPlot::EndPlot();
    }
}

// ADR-1020 (brief §24): the Sonic Garden's compact diagnostic view -- the Sonic Character's medium tier as bars
// (the slow tier as a tick on each), the musical context in numbers, and the interpreter's visual signals. Shown
// only when the project has a `sonic` block; everything here is also on the bus and in `--sonic-trace`.
void ControlPanel::drawSonic(app::Engine& engine) {
    const sonic::SonicSetup* setup = engine.activeSonicSetup();
    if (setup == nullptr || !ImGui::CollapsingHeader("Sonic", ImGuiTreeNodeFlags_DefaultOpen)) {
        return;
    }
    const sonic::SonicRuntime& rt = engine.sonicRuntime();
    const float barWidth = std::max(80.0f, ImGui::GetContentRegionAvail().x * 0.45f);
    const auto bar = [&](const char* label, float medium, float slow) {
        ImGui::TextUnformatted(label);
        ImGui::SameLine(110.0f);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        char text[16];
        std::snprintf(text, sizeof text, "%.2f", static_cast<double>(medium));
        ImGui::ProgressBar(std::clamp(medium, 0.0f, 1.0f), ImVec2(barWidth, 0.0f), text);
        // The slow tier: a tick where the identity sits.
        const float h = ImGui::GetItemRectSize().y;
        const float x = at.x + std::clamp(slow, 0.0f, 1.0f) * barWidth;
        ImGui::GetWindowDrawList()->AddLine(ImVec2(x, at.y), ImVec2(x, at.y + h), IM_COL32(255, 220, 120, 255), 2.0f);
    };
    ImGui::TextDisabled("SONIC CHARACTER  (bar: medium tier, tick: slow tier)");
    for (std::size_t i = 0; i < sonic::kDimensionCount; ++i) {
        bar(sonic::dimensionName(static_cast<sonic::Dimension>(i)), rt.medium()[i], rt.slow()[i]);
    }
    const sonic::TimbreFeatures& t = rt.timbre();
    ImGui::TextDisabled("%.0f dB  f0 %.0f Hz  harm %.2f  inharm %.2f  flat %.3f  diss %.3f  rolloff %.0f Hz",
                        static_cast<double>(t.loudnessDb), static_cast<double>(t.f0Hz),
                        static_cast<double>(t.harmonicity), static_cast<double>(t.inharmonicity),
                        static_cast<double>(t.flatness), static_cast<double>(t.dissonance),
                        static_cast<double>(t.rolloffHz));
    ImGui::Separator();
    if (engine.liveSonic()) {
        ImGui::TextDisabled("MUSICAL CONTEXT  (live MIDI)");
    } else {
        ImGui::TextDisabled("MUSICAL CONTEXT  (%zu notes)", setup->notes.notes.size());
    }
    const sonic::MusicalContext& c = rt.context();
    ImGui::Text("active %d   pitch %s   range %.0f st   velocity %.2f", c.active, sonic::pitchName(c.pitch).c_str(),
                static_cast<double>(c.range), static_cast<double>(c.velocity));
    ImGui::Text("density %.1f/s   rhythm %.1f/s   regularity %.2f   motion %.1f st   direction %+.2f",
                static_cast<double>(c.density), static_cast<double>(c.rhythm), static_cast<double>(c.regularity),
                static_cast<double>(c.motion), static_cast<double>(c.direction));
    ImGui::Text("duration %.2f s   legato %.2f   chord %.2f   tension %.2f   repetition %.2f   phrase %.2f",
                static_cast<double>(c.duration), static_cast<double>(c.legato), static_cast<double>(c.chord),
                static_cast<double>(c.tension), static_cast<double>(c.repetition), static_cast<double>(c.phrase));
    // The interpreter's outputs, whatever the project named them.
    const signals::SignalBus& bus = engine.signals();
    bool first = true;
    for (std::size_t i = 0; i < bus.size(); ++i) {
        const auto id = static_cast<signals::SignalId>(i);
        const std::string& name = bus.info(id).name;
        if (!name.starts_with("visual.")) {
            continue;
        }
        if (first) {
            ImGui::Separator();
            ImGui::TextDisabled("VISUAL INTERPRETER");
            first = false;
        }
        bar(name.c_str() + 7, bus.value(id), bus.value(id));
    }
}

void ControlPanel::drawForensicArms() {
    // §13 / renderer-forensics Phase 4.2. Drawn from one function into two panels -- Control's
    // compact section and the Performance dashboard -- so the two cannot come to offer different
    // arms. An arm that exists in one surface and not the other is how somebody clears a subsystem
    // that was never actually switched off.
    if (renderer == nullptr) {
        return;
    }
        rendering::SceneRenderer::PassToggles toggles = renderer->passToggles();
        bool changed = false;
        const auto arm = [&](const char* label, bool& value, const char* tip) {
            // Shown as "off" switches: the question being asked is always "does the symptom
            // survive without this", so the box that is *ticked* is the one taking something
            // away.
            bool disabled = !value;
            if (ImGui::Checkbox(label, &disabled)) {
                value = !disabled;
                changed = true;
            }
            if (ImGui::IsItemHovered()) {
                tooltip("%s", tip);
            }
        };
        arm("no shadows", toggles.shadows, "the cascade and spot depth passes");
        ImGui::SameLine();
        arm("no shadow mask", toggles.shadowMask, "the screen-space shadow mask; the lit pass "
                                                  "computes the term per pixel instead");
        arm("no AO", toggles.ao, "GTAO and its temporal resolve");
        ImGui::SameLine();
        arm("no volumetrics", toggles.volume, "the volumetric march and composite");
        ImGui::SameLine();
        arm("no post", toggles.post, "the built-in post chain");
        ImGui::SameLine();
        arm("no FXAA", toggles.antialias,
            "the edge antialiasing at the end of the post chain, on its own.\n\n"
            "Separate from 'no post', which also removes the tone map and changes the whole frame's brightness. This "
            "removes one filter and nothing else, so you can tell at a glance whether crawling edges come from FXAA.\n"
            "\nHow much antialiasing there is at all is post/output/antialias in the Parameters panel; this is the "
            "on/off for looking.");
        arm("no culling", toggles.culling, "submit everything, whatever the camera cull decided");
        ImGui::SameLine();
        arm("no water", toggles.water, "water surfaces are not drawn");
        arm("no transparency", toggles.transparency, "blended entities are not drawn");
        ImGui::SameLine();
        arm("no particles", toggles.particles, "no simulation and no draw, so switching it back "
                                               "on does not reveal a system that has been "
                                               "running invisibly");
        arm("no animation", toggles.animation, "skinned meshes draw in bind pose; the palettes "
                                               "are not uploaded at all");
        ImGui::SameLine();
        arm("freeze animation", toggles.animationMotion,
            "every skinned character holds the pose it has now. Unlike 'no animation', which takes the pose away and "
            "leaves a bind pose, this stops the character moving where it is, so a wrong pose and a pose that is not "
            "changing can be told apart.");
        arm("freeze the view", toggles.cameraMotion,
            "holds the view and projection the scene pass draws with, and ignores cull results decided against the "
            "camera that has since moved. The sky, the volumetrics and the particles read the live camera, so the "
            "frame still changes; what is frozen is the projection of the geometry.");
        if (changed) {
            renderer->setPassToggles(toggles);
        }
        const rendering::SceneRenderer::PassToggles defaults;
        // Asked of the arm table rather than restated here. The hand-written version of this
        // line had to be edited every time an arm was added, and the failure when it was not is
        // the worst one this panel has: the warning below goes quiet while an arm is off, so the
        // frame that is an A/B arm looks like the picture.
        bool anythingOff = false;
        for (const auto& entry : rendering::SceneRenderer::passArms()) {
            anythingOff = anythingOff || !(toggles.*(entry.flag));
        }
        if (anythingOff) {
            // Loud, because a frame with an arm switched off is not a frame anybody should
            // judge the renderer by, and this panel is not always on screen.
            ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.2f, 1.0f),
                               "isolation active: this frame is an A/B arm, not the picture");
            ImGui::SameLine();
            if (ImGui::SmallButton("restore all")) {
                renderer->setPassToggles(defaults);
            }
        }
}

// §13. "Why is this frame expensive?" answered without reading a log.
//
// The data has been machine-readable since ADR-148 -- `--bench-json` carries percentiles, counters
// and conditions -- and had no surface at all, which is the one gap in this area the assessment says
// genuinely needs a person rather than an agent. This is that surface.
//
// Three things it deliberately does and one it deliberately does not. It shows a *window* rather
// than this frame, because a single sample of a frame time on this machine says very little -- the
// same unmodified scene has measured 10.9 ms and 13.7 ms in consecutive runs. It sorts the phases
// by cost, because the question is always "what is the biggest thing" and a fixed order makes that
// a reading exercise. It puts the isolation arms in the same panel, because the next question after
// "the scene pass is 11 ms" is "of what", and that is an arm away.
//
// What it does not do is present any of these numbers as a measurement. Timings taken while an
// editor is drawing are not evidence (ADR-170), and the panel says so rather than letting a figure
// read off it be quoted later.
void ControlPanel::drawPerformanceDashboard(app::Engine& engine, const FrameStats& stats) {
    helpHeader("performance/diagnosis");

    // ---- the window -----------------------------------------------------------------------------
    frameMsHistory_[perfCursor_] = static_cast<float>(stats.frameIntervalMs);
    gpuMsHistory_[perfCursor_] = static_cast<float>(stats.gpuFrameMs >= 0.0 ? stats.gpuFrameMs : 0.0);
    perfCursor_ = (perfCursor_ + 1) % kPerfHistory;
    ++perfSamples_;
    const std::size_t filled = std::min<std::size_t>(perfSamples_, kPerfHistory);

    // Median and the tail, not the mean: one 40 ms hitch moves a mean and is exactly the thing a
    // person is usually looking for, so it gets its own number instead of being averaged away.
    std::vector<float> sorted(frameMsHistory_.begin(), frameMsHistory_.begin() + static_cast<long>(filled));
    std::sort(sorted.begin(), sorted.end());
    const auto at = [&](double q) {
        if (sorted.empty()) {
            return 0.0f;
        }
        const auto i = static_cast<std::size_t>(q * static_cast<double>(sorted.size() - 1));
        return sorted[i];
    };
    ImGui::Text("%.1f fps   frame %.2f ms median, %.2f ms p95, %.2f ms worst   over %zu frames",
                stats.fps, at(0.5), at(0.95), sorted.empty() ? 0.0f : sorted.back(), filled);
    ImGui::Text("cpu work %.2f ms   gpu %s   %ux%u", stats.cpuFrameMs,
                stats.gpuFrameMs >= 0.0 ? fmt::format("{:.2f} ms", stats.gpuFrameMs).c_str() : "n/a",
                stats.width, stats.height);
    // §15-§17 / §41. The line that answers "why does this look softer than it did a moment ago",
    // and the one a reader needs before any per-pixel figure on this panel means anything. Shown
    // only when the two extents differ, so an editor keeping up says nothing new.
    if (stats.sceneWidth > 0 && stats.sceneHeight > 0 &&
        (stats.sceneWidth != stats.width || stats.sceneHeight != stats.height)) {
        const double canvasMpx = static_cast<double>(stats.width) * stats.height / 1.0e6;
        const double sceneMpx = static_cast<double>(stats.sceneWidth) * stats.sceneHeight / 1.0e6;
        ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.35f, 1.0f),
                           "world drawn at %ux%u (%.2f of %.2f Mpx) and sharpened up",
                           stats.sceneWidth, stats.sceneHeight, sceneMpx, canvasMpx);
        if (ImGui::IsItemHovered()) {
            tooltip("The viewport's adaptive render scale (Settings > Rendering). The scene renders below the canvas "
                    "resolution and is filtered up to fit; the scene, its parameters and renders are unaffected. It "
                    "engages only when the GPU is over budget and the frame is waiting on it, and steps back up when "
                    "the scene gets cheaper.");
        }
    }
    if (filled > 2) {
        const float ceiling = std::max(sorted.back() * 1.1f, 20.0f);
        ImGui::PlotLines("##frame", frameMsHistory_.data(), static_cast<int>(kPerfHistory),
                         static_cast<int>(perfCursor_), "frame ms", 0.0f, ceiling, ImVec2(-1, 48));
        if (stats.gpuFrameMs >= 0.0) {
            ImGui::PlotLines("##gpu", gpuMsHistory_.data(), static_cast<int>(kPerfHistory),
                             static_cast<int>(perfCursor_), "gpu ms", 0.0f, ceiling, ImVec2(-1, 48));
        }
    }
    ImGui::TextColored(ImVec4(0.65f, 0.65f, 0.7f, 1.0f),
                       "a timing taken while the editor is drawing is not a measurement");
    if (ImGui::IsItemHovered()) {
        tooltip("Other GPU work, including this window, skews the timing. These figures help find\n"
                "the big cost; for a number worth quoting, use a headless benchmark run.");
    }
    // ADR-1100: target, budget, headroom, the graph, GPU by category, resources and Optimize.
    drawLivePerformance(stats);

    // ---- where the GPU time goes ----------------------------------------------------------------
    //
    // Summed per label, because several passes share one by design (two cascades, a bloom pyramid,
    // a scene pass split around the SDF raymarch) and it is the phase's total that an arm moves.
    if (renderer != nullptr) {
        const std::vector<gpu::TimelineInterval> byLabel =
            rendering::sumByLabel(renderer->timeline().passes());
        if (!byLabel.empty()) {
            ImGui::SeparatorText("GPU passes, this frame");
            std::vector<gpu::TimelineInterval> rows = byLabel;
            std::sort(rows.begin(), rows.end(),
                      [](const gpu::TimelineInterval& a, const gpu::TimelineInterval& b) { return a.ms > b.ms; });
            double total = 0.0;
            for (const auto& r : rows) {
                total += r.ms;
            }
            const double widest = rows.empty() ? 1.0 : std::max(rows.front().ms, 1e-6);
            for (const auto& r : rows) {
                // A bar rather than a column of numbers: the shape of the answer is "one of these is
                // most of it", and a bar says that at a glance where eleven decimals do not.
                ImGui::ProgressBar(static_cast<float>(r.ms / widest), ImVec2(-190, 0), "");
                ImGui::SameLine();
                ImGui::Text("%6.3f ms  %4.1f%%  %s", r.ms, total > 0.0 ? 100.0 * r.ms / total : 0.0,
                            r.label.c_str());
            }
            ImGui::TextDisabled("%zu labels, %.3f ms attributed", rows.size(), total);
        }
    }

    // ---- where the CPU time goes ----------------------------------------------------------------
    if (renderer != nullptr) {
        const rendering::CpuFrameBreakdown& cpu = renderer->stats().cpu;
        ImGui::SeparatorText("CPU phases, this frame");
        struct Row {
            const char* name;
            double ms;
        };
        std::array<Row, 15> rows{{
            {"uploads", cpu.uploadsMs},         {"lights", cpu.lightsMs},
            {"objects", cpu.objectsMs},         {"fields", cpu.fieldsMs},
            {"simulation", cpu.simulationMs},   {"particles", cpu.particlesMs},
            {"procedural", cpu.proceduralMs},   {"sdf", cpu.sdfMs},
            {"shadow encode", cpu.shadowEncodeMs}, {"background encode", cpu.backgroundEncodeMs},
            {"depth encode", cpu.depthEncodeMs}, {"scene encode", cpu.sceneEncodeMs},
            {"volume encode", cpu.volumeEncodeMs}, {"post encode", cpu.postEncodeMs},
            {"tonemap encode", cpu.tonemapEncodeMs},
        }};
        std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.ms > b.ms; });
        const double widest = std::max(rows.front().ms, 1e-6);
        for (const Row& r : rows) {
            if (r.ms < 0.005) {
                continue; // below the clock's own resolution; a row of zeroes is noise, not data
            }
            ImGui::ProgressBar(static_cast<float>(r.ms / widest), ImVec2(-190, 0), "");
            ImGui::SameLine();
            ImGui::Text("%6.3f ms  %s", r.ms, r.name);
        }
        // Stated rather than hidden: the phases are a partition of `render()`, so anything they do
        // not account for is real time spent somewhere nobody has labelled.
        ImGui::TextDisabled("total %.3f ms, of which %.3f ms unattributed", cpu.totalMs,
                            cpu.unattributedMs());
    }

    // ---- what the frame contains ----------------------------------------------------------------
    ImGui::SeparatorText("What the frame contains");
    ImGui::Text("%u draws   %u triangles   %u entities", stats.drawCalls, stats.triangles,
                renderer != nullptr ? renderer->stats().entities : 0u);
    if (renderer != nullptr) {
        const auto& rs = renderer->stats();
        ImGui::Text("%u shadow casters   %u lights shaded", rs.shadowCasters, rs.shadedLights);
    }
    if (stats.procedural.objects > 0) {
        const auto& pr = stats.procedural;
        ImGui::Text("procedural: %u objects, %llu instances (%llu visible, %llu culled)", pr.objects,
                    static_cast<unsigned long long>(pr.instances),
                    static_cast<unsigned long long>(pr.visibleInstances),
                    static_cast<unsigned long long>(pr.culledInstances));
        ImGui::Text("  lod rungs %llu / %llu / %llu / %llu", static_cast<unsigned long long>(pr.lodCounts[0]),
                    static_cast<unsigned long long>(pr.lodCounts[1]),
                    static_cast<unsigned long long>(pr.lodCounts[2]),
                    static_cast<unsigned long long>(pr.lodCounts[3]));
    }
    // ADR-351: entity LOD, beside the scatter's ladder rather than folded into it. The two answer
    // the same question about different populations, and one number covering "the hero tree
    // demoted" and "eighty thousand ferns demoted" is a number nobody can read. Shown only when
    // something in the scene has a chain, which is nothing until a node asks.
    if (renderer != nullptr && renderer->stats().entityLod.drawables > 0) {
        const auto& el = renderer->stats().entityLod;
        ImGui::Text("entity lod: %u of %u demoted, %llu -> %llu triangles (%.1f%%)", el.demoted,
                    el.drawables, static_cast<unsigned long long>(el.sourceTriangles),
                    static_cast<unsigned long long>(el.drawnTriangles),
                    100.0 * static_cast<double>(el.ratio()));
        ImGui::Text("  rungs %u / %u / %u / %u / %u   %u changed   %u held", el.rungs[0], el.rungs[1],
                    el.rungs[2], el.rungs[3], el.rungs[4], el.changed, el.held);
        if (el.held > 0) {
            ImGui::SameLine();
            ImGui::TextDisabled("(hysteresis is on: what you see depends on how the camera arrived)");
        }
    }
    if (stats.particles.systems > 0) {
        ImGui::Text("particles: %u systems, %u capacity, %u emitted this frame", stats.particles.systems,
                    stats.particles.capacity, stats.particles.emittedThisFrame);
    }
    if (stats.sdf.objects > 0) {
        ImGui::Text("sdf: %u objects (%u raymarched, %u meshed)", stats.sdf.objects, stats.sdf.raymarchObjects,
                    stats.sdf.meshObjects);
        if (stats.sdf.sampledRays > 0) { // ADR-1002
            ImGui::Text("sdf march: pass %.2f ms  steps avg %.1f max %u  hit %.0f%%  out of steps %.1f%%",
                        stats.sdf.raymarchMs, stats.sdf.avgSteps, stats.sdf.maxSteps, 100.0 * stats.sdf.hitRatio,
                        100.0 * stats.sdf.exhaustedRatio);
        }
    }
    ImGui::TextDisabled("%s / %s", stats.adapter.c_str(), stats.backend.c_str());

    ImGui::SeparatorText("Counts and memory");
    drawPerformanceDetail(engine, stats);

    // ---- the arms -------------------------------------------------------------------------------
    //
    // In this panel because the next question after "the scene pass is most of it" is "of what",
    // and the answer is one tick away.
    ImGui::SeparatorText("Take a subsystem away");
    drawForensicArms();
    static_cast<void>(engine);
}

// The counts the dashboard's own lines leave out: what the GPU procedural systems hold, the analysis and modulation cost,
// the procedural, culling, SDF and particle detail, and one selected object's renderer diagnostic. They were the Control
// panel's performance summary; they live here so no number was lost with it.
void ControlPanel::drawPerformanceDetail(app::Engine& engine, const FrameStats& stats) {
    // ADR-1116..1120: the GPU procedural systems, which hold memory Dawn counts but does not name.
    if (stats.procedural.generatorObjects > 0) {
        const auto& pr = stats.procedural;
        ImGui::Text("generators: %u objects  %llu window cells  %.1f MB records  pass %.3f ms", pr.generatorObjects,
                    static_cast<unsigned long long>(pr.generatorCells),
                    static_cast<double>(pr.generatorBytes) / (1024.0 * 1024.0), pr.generatorMs);
    }
    if (stats.fieldAudio.bound) {
        ImGui::Text("audio fields: newest row %lld  %u rows uploaded  ring %.2f MB",
                    static_cast<long long>(stats.fieldAudio.newestRow), stats.fieldAudio.rowsUploaded,
                    static_cast<double>(stats.fieldAudio.ringBytes) / (1024.0 * 1024.0));
    }
    if (stats.simulation.grids > 0) {
        const auto& sim = stats.simulation;
        ImGui::Text("simulation: %u grids  %llu agents  %u steps  state %.1f MB  %u checkpoints %.1f MB%s",
                    sim.grids, static_cast<unsigned long long>(sim.agents), sim.steps,
                    static_cast<double>(sim.stateBytes) / (1024.0 * 1024.0), sim.checkpoints,
                    static_cast<double>(sim.checkpointBytes) / (1024.0 * 1024.0),
                    sim.restores > 0 ? "  (seek restored a checkpoint)" : "");
    }

    ImGui::Text("%ux%u  %u draws  %u tris  analysis %.0f us/hop (%llu frames)  modulation %.0f us", stats.width,
                stats.height, stats.drawCalls, stats.triangles, engine.stats().analysisHopMicros,
                static_cast<unsigned long long>(engine.stats().analysisFrames), engine.stats().modulationMicros);
    if (stats.procedural.objects > 0) {
        const auto& pr = stats.procedural;
        ImGui::Text("procedural: %u objects  %llu instances  %u src tris  %llu logical tris  %u deformers  %.1f KB instance buffers  cpu %.3f ms",
                    pr.objects, static_cast<unsigned long long>(pr.instances), pr.sourceTriangles,
                    static_cast<unsigned long long>(pr.logicalTriangles), pr.deformers,
                    static_cast<double>(pr.instanceBufferBytes) / 1024.0, pr.cpuUpdateMs);
        if (pr.effectorObjects > 0 || pr.fieldDeformers > 0 || pr.pointObjects > 0) {
            ImGui::Text("fields: %u effector objects  %llu records  %u effectors  pass %.3f ms  %u field deformers  %u point objects",
                        pr.effectorObjects, static_cast<unsigned long long>(pr.effectorInstances), pr.effectors,
                        pr.effectorPassMs, pr.fieldDeformers, pr.pointObjects);
        }
        // Culling / LOD (ADR-029). The counts come from an asynchronous readback, so they trail
        // the drawn frame by a frame or two; the pass time is the GPU timer's.
        if (pr.cullObjects > 0) {
            ImGui::Text("culling: %u objects  %llu visible  %llu culled  lod %llu/%llu/%llu/%llu  pass %.3f ms",
                        pr.cullObjects, static_cast<unsigned long long>(pr.visibleInstances),
                        static_cast<unsigned long long>(pr.culledInstances),
                        static_cast<unsigned long long>(pr.lodCounts[0]),
                        static_cast<unsigned long long>(pr.lodCounts[1]),
                        static_cast<unsigned long long>(pr.lodCounts[2]),
                        static_cast<unsigned long long>(pr.lodCounts[3]), pr.cullMs);
        }
    }
    if (stats.sdf.objects > 0) {
        ImGui::Text("sdf: %u objects (%u raymarched, %u meshed)  %u packed nodes  %u mesh tris  pass %.3f ms",
                    stats.sdf.objects, stats.sdf.raymarchObjects, stats.sdf.meshObjects, stats.sdf.packedNodes,
                    stats.sdf.meshTriangles, stats.sdf.raymarchMs);
        if (stats.sdf.sampledRays > 0) { // ADR-1002
            ImGui::Text("sdf march: steps avg %.1f max %u  hit %.0f%%  out of steps %.1f%%  (%u sampled rays)",
                        stats.sdf.avgSteps, stats.sdf.maxSteps, 100.0 * stats.sdf.hitRatio,
                        100.0 * stats.sdf.exhaustedRatio, stats.sdf.sampledRays);
        }
    }
    if (stats.particles.systems > 0) {
        ImGui::Text("particles: %u systems  %u capacity  %u emitted  simulate %.3f ms", stats.particles.systems,
                    stats.particles.capacity, stats.particles.emittedThisFrame, stats.particles.simulateMs);
    }
    if (renderer != nullptr && !world.debug.selectedEntity.empty()) {
        if (const auto* object = renderer->diagnosticObject(world.debug.selectedEntity); object != nullptr) {
            const auto& frame = renderer->diagnosticFrame();
            if (ImGui::TreeNode("Selected renderer diagnostic")) {
                ImGui::Text("frame %llu  entity %zu  slot %s", static_cast<unsigned long long>(frame.frameIndex),
                            object->entityIndex,
                            !object->submitted ? "unassigned" : std::to_string(object->objectSlot).c_str());
                ImGui::Text("world (%.4f, %.4f, %.4f)", static_cast<double>(object->worldPosition.x),
                            static_cast<double>(object->worldPosition.y), static_cast<double>(object->worldPosition.z));
                ImGui::Text("bounds min (%.3f, %.3f, %.3f)", static_cast<double>(object->worldBoundsMin.x),
                            static_cast<double>(object->worldBoundsMin.y), static_cast<double>(object->worldBoundsMin.z));
                ImGui::Text("bounds max (%.3f, %.3f, %.3f)", static_cast<double>(object->worldBoundsMax.x),
                            static_cast<double>(object->worldBoundsMax.y), static_cast<double>(object->worldBoundsMax.z));
                ImGui::Text("frustum margins L %.3f R %.3f B %.3f T %.3f N %.3f F %.3f",
                            static_cast<double>(object->frustumMargins[0]), static_cast<double>(object->frustumMargins[1]),
                            static_cast<double>(object->frustumMargins[2]), static_cast<double>(object->frustumMargins[3]),
                            static_cast<double>(object->frustumMargins[4]), static_cast<double>(object->frustumMargins[5]));
                ImGui::Text("camera (%.4f, %.4f, %.4f)", static_cast<double>(frame.cameraPosition.x),
                            static_cast<double>(frame.cameraPosition.y), static_cast<double>(frame.cameraPosition.z));
                ImGui::Text("reason %s", object->cullReason.c_str());
                if (object->rigIndex != std::numeric_limits<std::uint32_t>::max()) {
                    ImGui::Text("rig %u  joints %u  palette v%llu  time %.4f", object->rigIndex,
                                object->jointCount, static_cast<unsigned long long>(object->paletteVersion),
                                object->paletteTime);
                }
                ImGui::Text("visible %s  culled %s  submitted %s  finite %s", object->visible ? "yes" : "no",
                            object->cameraCulled ? "yes" : "no", object->submitted ? "yes" : "no",
                            object->finite ? "yes" : "no");
                for (int row = 0; row < 4; ++row) {
                    ImGui::Text("model %d  %.4f  %.4f  %.4f  %.4f", row,
                                static_cast<double>(object->worldMatrix[0][row]),
                                static_cast<double>(object->worldMatrix[1][row]),
                                static_cast<double>(object->worldMatrix[2][row]),
                                static_cast<double>(object->worldMatrix[3][row]));
                }
                ImGui::TreePop();
            }
        }
    }
}


void ControlPanel::drawShadersTab(app::Engine& engine) {
    helpHeader("shaders/overview");

    if (ImGui::Button("Add background...") && onOpenShader) {
        onOpenShader();
    }
    ImGui::SameLine();
    if (ImGui::Button("Add post...") && onOpenPostShader) {
        onOpenPostShader();
    }
    ImGui::SameLine();
    ImGui::TextDisabled("%zu reload(s) this session", engine.shaderLayers().reloadsThisSession());
    ImGui::Separator();
    auto& layers = engine.shaderLayers();
    std::uint32_t removeId = 0;
    std::uint32_t moveId = 0;
    int moveDelta = 0;
    std::uint32_t reloadId = 0;
    for (const auto& layer : layers.layers()) {
        ImGui::PushID(static_cast<int>(layer->id));
        ImGui::Checkbox("##on", &layer->enabled);
        ImGui::SameLine();
        ImGui::Text("%s  [%s]  %zu inputs, %zu passes", layer->name.c_str(), shaders::layerStageName(layer->stage),
                    layer->parsed.description.inputs.size(), layer->parsed.description.passes.size());
        ImGui::SameLine();
        if (ImGui::SmallButton("^")) {
            moveId = layer->id;
            moveDelta = -1;
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("v")) {
            moveId = layer->id;
            moveDelta = 1;
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("reload")) {
            reloadId = layer->id;
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("x")) {
            removeId = layer->id;
        }
        ImGui::TextDisabled("%s", layer->path.string().c_str());
        std::string error = layer->parseError;
        if (error.empty() && shaderErrorFor) {
            error = shaderErrorFor(layer->id);
        }
        if (!error.empty()) {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "%s", error.c_str());
            ImGui::PopTextWrapPos();
        }
        ImGui::PopID();
    }
    if (removeId != 0) {
        engine.removeShaderLayer(removeId);
    }
    if (moveId != 0) {
        layers.move(moveId, moveDelta);
    }
    if (reloadId != 0) {
        (void)layers.reload(reloadId);
    }
    if (layers.size() == 0) {
        ImGui::TextDisabled("no user shaders; drop a .wgsl file on the window or use Add");
    }
    ImGui::TextDisabled("inputs appear in the Parameters window under 'shader'");
}


void ControlPanel::addNodeByHand(app::Engine& engine, scene::CompositionNode node) {
    editor.history().push(measuredEdit(engine, "Add " + node.name, [&] {
        if (auto r = engine.addNode(std::move(node)); !r) {
            status_ = r.error().message;
        }
    }));
}

void ControlPanel::drawSceneTab(app::Engine& engine) {
    auto* comp = engine.composition();
    if (comp == nullptr) {
        ImGui::TextDisabled("current scene: %s (not a composition)", engine.controller().name().c_str());
        if (ImGui::Button("New composition")) {
            engine.newComposition();
        }
        ImGui::SameLine();
        ImGui::TextDisabled("or add a node to convert");
    } else {
        ImGui::Text("composition '%s': %zu nodes, radius %.2f", comp->name().c_str(), comp->nodeCount(),
                    static_cast<double>(comp->boundsRadius()));
        if (!engine.compositionPath().empty()) {
            ImGui::TextDisabled("%s", engine.compositionPath().string().c_str());
        }
    }
    ImGui::Separator();
    static const char* kinds[] = {"gltf", "orb", "grid", "particles", "scene", "procedural", "field", "spline", "sdf"};
    ImGui::SetNextItemWidth(110);
    // IM_ARRAYSIZE, not a literal: the count said 6 against a nine-entry list, so `field`,
    // `spline` and `sdf` could not be added from this menu at all -- three node kinds the rest
    // of the editor supports fully, unreachable because a number did not move when the list grew.
    ImGui::Combo("##nodekind", &newNodeKind_, kinds, IM_ARRAYSIZE(kinds));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140);
    ImGui::InputText("##nodename", nodeName_, sizeof(nodeName_));
    ImGui::SameLine();
    const auto kind = static_cast<scene::NodeKind>(newNodeKind_);
    if (kind == scene::NodeKind::Gltf) {
        if (ImGui::Button("Add glTF node...") && onAddGltfNode) {
            onAddGltfNode();
        }
    } else if (kind == scene::NodeKind::Scene) {
        if (ImGui::Button("Add scene node...") && onAddSceneNode) {
            onAddSceneNode();
        }
    } else if (ImGui::Button("Add node")) {
        scene::CompositionNode node;
        node.name = nodeName_[0] ? nodeName_ : "node";
        node.kind = kind;
        addNodeByHand(engine, std::move(node));
    }
    if (comp == nullptr) {
        return;
    }
    ImGui::Separator();
    std::string removeName;
    for (const auto& node : comp->nodes()) {
        ImGui::PushID(node->name.c_str());
        ImGui::Text("%s  [%s]%s", node->name.c_str(), scene::nodeKindName(node->kind),
                    node->asset.empty() ? "" : (std::string("  ") + node->asset.filename().string()).c_str());
        ImGui::SameLine(ImGui::GetContentRegionAvail().x - 24);
        if (ImGui::SmallButton("x")) {
            removeName = node->name;
        }
        ImGui::PopID();
    }
    if (!removeName.empty()) {
        editor.history().push(measuredEdit(engine, "Delete " + removeName, [&] { engine.removeNode(removeName); }));
        editor.reconcile(engine);
    }
    ImGui::TextDisabled("node transforms and overrides: Parameters window, group 'nodes'");
}


void ControlPanel::drawTimelineTab(app::Engine& engine) {
    using namespace params;
    auto& timeline = engine.timeline();
    const auto& clock = engine.timelineClock();
    ImGui::Checkbox("enabled", &timeline.enabled);
    ImGui::SameLine();
    ImGui::Text("t = %.2f s, beat %.2f", clock.seconds, clock.beats);
    if (const auto cue = engine.cueState(); cue.index >= 0 &&
                                            static_cast<std::size_t>(cue.index) < timeline.cues().size()) {
        ImGui::SameLine();
        ImGui::TextDisabled("cue '%s' %.0f%%", timeline.cues()[static_cast<std::size_t>(cue.index)].name.c_str(),
                            static_cast<double>(cue.progress) * 100.0);
    }
    ImGui::Separator();

    // ---- add a key for a parameter at the current time ----
    static const char* interps[] = {"step", "linear", "smooth", "easeIn", "easeOut", "easeInOut", "bezier"};
    static const char* bases[] = {"seconds", "beats"};
    std::vector<const char*> targets;
    for (const auto* p : engine.params().ordered()) {
        if (p->flags().modulatable) {
            targets.push_back(p->path().c_str());
        }
    }
    keyTarget_ = std::clamp(keyTarget_, 0, std::max(0, static_cast<int>(targets.size()) - 1));
    ImGui::SetNextItemWidth(220);
    ImGui::Combo("##keytarget", &keyTarget_, targets.data(), static_cast<int>(targets.size()));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(90);
    ImGui::Combo("##keyinterp", &keyInterp_, interps, 7);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(80);
    ImGui::Combo("##keybase", &keyBase_, bases, 2);
    ImGui::SameLine();
    if (ImGui::Button("Add key") && !targets.empty()) {
        engine.recordKey(targets[static_cast<std::size_t>(keyTarget_)], -1, static_cast<KeyInterp>(keyInterp_),
                         static_cast<TimeBase>(keyBase_));
    }

    // ---- tracks ----
    int removeTrack = -1;
    auto& tracks = timeline.tracks();
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        auto& track = tracks[i];
        ImGui::PushID(static_cast<int>(i));
        ImGui::Checkbox("##on", &track.enabled);
        ImGui::SameLine();
        const bool open = ImGui::TreeNodeEx("track", ImGuiTreeNodeFlags_None, "%s%s  (%zu keys, %s%s)",
                                            track.target.c_str(), track.param == nullptr ? " [unbound]" : "",
                                            track.keys.size(), timeBaseName(track.timeBase),
                                            track.loopLength > 0.0 ? ", loop" : "");
        ImGui::SameLine(ImGui::GetContentRegionAvail().x - 24);
        if (ImGui::SmallButton("x")) {
            removeTrack = static_cast<int>(i);
        }
        if (open) {
            static const char* modes[] = {"replace", "add", "multiply"};
            int mode = static_cast<int>(track.mode);
            ImGui::SetNextItemWidth(90);
            if (ImGui::Combo("mode", &mode, modes, 3)) {
                track.mode = static_cast<TrackMode>(mode);
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(90);
            auto loop = static_cast<float>(track.loopLength);
            if (ImGui::DragFloat("loop", &loop, 0.1f, 0.0f, 3600.0f, "%.2f")) {
                track.loopLength = static_cast<double>(std::max(0.0f, loop));
            }
            // Curve preview over the key span (component 0).
            if (!track.keys.empty() && ImPlot::BeginPlot("##curve", ImVec2(-1, 90), ImPlotFlags_NoLegend | ImPlotFlags_NoMenus)) {
                const double t0 = track.firstKeyTime();
                const double t1 = std::max(track.lastKeyTime(), t0 + 1e-3);
                const double span = track.loopLength > 0.0 ? std::max(track.loopLength, t1 - t0) : (t1 - t0);
                constexpr int kSamples = 128;
                plotX_.resize(kSamples);
                std::vector<float> ys(kSamples);
                for (int k = 0; k < kSamples; ++k) {
                    const double t = t0 + span * k / (kSamples - 1);
                    plotX_[static_cast<std::size_t>(k)] = static_cast<float>(t);
                    ys[static_cast<std::size_t>(k)] = track.evaluate(t)[0];
                }
                ImPlot::SetupAxes(nullptr, nullptr, ImPlotAxisFlags_NoDecorations, ImPlotAxisFlags_AutoFit);
                ImPlot::SetupAxisLimits(ImAxis_X1, t0, t0 + span, ImPlotCond_Always);
                ImPlot::PlotLine("value", plotX_.data(), ys.data(), kSamples);
                const double now = track.localTime(clock.at(track.timeBase));
                const double nowX[1] = {now};
                ImPlot::PlotInfLines("now", nowX, 1);
                // Curve editor: every key (component 0) is a draggable point; time re-sorts on
                // release so the curve stays a function of time while dragging.
                bool dragging = false;
                for (std::size_t k = 0; k < track.keys.size(); ++k) {
                    auto& key = track.keys[k];
                    double kx = key.time;
                    double ky = static_cast<double>(key.value[0]);
                    bool held = false;
                    if (ImPlot::DragPoint(static_cast<int>(k), &kx, &ky, ImVec4(1.0f, 0.75f, 0.3f, 1.0f), 6.0f, ImPlotDragToolFlags_None, nullptr, nullptr, &held)) {
                        key.time = std::max(0.0, kx);
                        key.value[0] = static_cast<float>(ky);
                    }
                    dragging = dragging || held;
                }
                if (!dragging && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    track.sortKeys();
                }
                ImPlot::EndPlot();
            }
            int removeKey = -1;
            bool resort = false;
            const std::size_t comps = track.keyedComponents();
            for (std::size_t k = 0; k < track.keys.size(); ++k) {
                auto& key = track.keys[k];
                ImGui::PushID(static_cast<int>(k));
                ImGui::SetNextItemWidth(70);
                auto t = static_cast<float>(key.time);
                if (ImGui::DragFloat("##t", &t, 0.01f, 0.0f, 0.0f, "%.2f")) {
                    key.time = static_cast<double>(std::max(0.0f, t));
                    resort = true;
                }
                ImGui::SameLine();
                ImGui::SetNextItemWidth(160);
                ImGui::DragScalarN("##v", ImGuiDataType_Float, key.value.data(), static_cast<int>(std::min<std::size_t>(comps, 4)), 0.01f);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(90);
                int interp = static_cast<int>(key.interp);
                if (ImGui::Combo("##i", &interp, interps, 7)) {
                    key.interp = static_cast<KeyInterp>(interp);
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("x")) {
                    removeKey = static_cast<int>(k);
                }
                ImGui::PopID();
            }
            if (removeKey >= 0) {
                track.keys.erase(track.keys.begin() + removeKey);
            }
            if (resort && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                track.sortKeys();
            }
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    if (removeTrack >= 0) {
        timeline.removeTrack(static_cast<std::size_t>(removeTrack));
    }

    // ---- cues ----
    ImGui::Separator();
    ImGui::TextUnformatted("Cues");
    std::vector<const char*> presetNames;
    presetNames.push_back("(marker)");
    for (const auto& preset : engine.presets().presets()) {
        presetNames.push_back(preset.name.c_str());
    }
    cuePreset_ = std::clamp(cuePreset_, 0, static_cast<int>(presetNames.size()) - 1);
    ImGui::SetNextItemWidth(100);
    ImGui::InputText("##cuename", cueName_, sizeof(cueName_));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120);
    ImGui::Combo("##cuepreset", &cuePreset_, presetNames.data(), static_cast<int>(presetNames.size()));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(70);
    ImGui::DragFloat("morph s", &cueMorph_, 0.05f, 0.0f, 60.0f, "%.2f");
    ImGui::SameLine();
    if (ImGui::Button("Add cue at t")) {
        Cue cue;
        cue.time = clock.seconds;
        cue.name = cueName_[0] ? cueName_ : "cue";
        cue.preset = cuePreset_ > 0 ? presetNames[static_cast<std::size_t>(cuePreset_)] : "";
        cue.morphSeconds = static_cast<double>(cueMorph_);
        timeline.addCue(std::move(cue));
    }
    int removeCue = -1;
    auto& cues = timeline.cues();
    for (std::size_t i = 0; i < cues.size(); ++i) {
        auto& cue = cues[i];
        ImGui::PushID(static_cast<int>(i) + 10000);
        ImGui::SetNextItemWidth(70);
        auto t = static_cast<float>(cue.time);
        if (ImGui::DragFloat("##ct", &t, 0.01f, 0.0f, 0.0f, "%.2f")) {
            cue.time = static_cast<double>(std::max(0.0f, t));
        }
        ImGui::SameLine();
        ImGui::Text("%s -> %s (%.2f s morph, %s)", cue.name.c_str(), cue.preset.empty() ? "marker" : cue.preset.c_str(),
                    cue.morphSeconds, timeBaseName(cue.timeBase));
        ImGui::SameLine();
        if (ImGui::SmallButton("x")) {
            removeCue = static_cast<int>(i);
        }
        ImGui::PopID();
    }
    if (removeCue >= 0) {
        timeline.removeCue(static_cast<std::size_t>(removeCue));
    } else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        timeline.sortCues();
    }
}


// ADR-2426 (F-8): the OSC receiver's own row, for Show setup (the Control tab has the whole map).
void ControlPanel::drawLiveOsc(app::Engine& engine) {
    auto& hub = engine.control();
    auto& map = hub.map();
    const auto status = hub.status();
    bool ioChanged = ImGui::Checkbox("OSC", &map.oscEnabled);
    ImGui::SameLine();
    int port = map.oscPort;
    ImGui::SetNextItemWidth(80);
    if (ImGui::InputInt("port", &port, 0, 0, ImGuiInputTextFlags_EnterReturnsTrue)) {
        map.oscPort = static_cast<std::uint16_t>(std::clamp(port, 0, 65535));
        ioChanged = true;
    }
    if (status.oscOpen) {
        ImGui::TextDisabled("listening on %s:%u%s: %llu msgs", status.oscBind.c_str(), status.oscPort,
                            status.oscExposed ? " (reachable from the network)" : "",
                            static_cast<unsigned long long>(status.osc.messages));
    } else {
        ImGui::TextDisabled("%s", !status.oscError.empty() ? status.oscError.c_str()
                                  : hub.liveOsc()           ? "closed"
                                                            : "off for this run (--osc-port / --osc-bind opens it)");
    }
    if (ioChanged) {
        hub.applyIo();
    }
}

void ControlPanel::drawControlTab(app::Engine& engine) {
    auto& hub = engine.control();
    auto& map = hub.map();
    const auto status = hub.status();
    // ---- OSC ----
    bool ioChanged = false;
    ioChanged |= ImGui::Checkbox("OSC", &map.oscEnabled);
    ImGui::SameLine();
    int port = map.oscPort;
    ImGui::SetNextItemWidth(80);
    if (ImGui::InputInt("port", &port, 0, 0, ImGuiInputTextFlags_EnterReturnsTrue)) {
        map.oscPort = static_cast<std::uint16_t>(std::clamp(port, 0, 65535));
        ioChanged = true;
    }
    ImGui::SameLine();
    if (status.oscOpen) {
        // ADR-2133: the interface too, and in the warning colour when other machines can reach it.
        const ImVec4 colour = status.oscExposed ? ImVec4(1.0f, 0.5f, 0.3f, 1.0f) : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
        ImGui::TextColored(colour, "listening on %s:%u%s: %llu msgs, %llu errors", status.oscBind.c_str(), status.oscPort,
                            status.oscExposed ? " (reachable from the network)" : "",
                            static_cast<unsigned long long>(status.osc.messages),
                            static_cast<unsigned long long>(status.osc.errors));
    } else {
        ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.3f, 1.0f), "%s",
                           !status.oscError.empty() ? status.oscError.c_str()
                           : hub.liveOsc()           ? "closed"
                                                     : "off for this run");
    }
    char prefix[64];
    std::snprintf(prefix, sizeof(prefix), "%s", map.oscPrefix.c_str());
    ImGui::SetNextItemWidth(120);
    if (ImGui::InputText("prefix", prefix, sizeof(prefix), ImGuiInputTextFlags_EnterReturnsTrue)) {
        map.oscPrefix = prefix;
    }
    ImGui::SameLine();
    ImGui::Checkbox("direct scheme", &map.directOsc);
    // ---- MIDI ----
    ioChanged |= ImGui::Checkbox("MIDI", &map.midiEnabled);
    ImGui::SameLine();
    char filter[64];
    std::snprintf(filter, sizeof(filter), "%s", map.midiFilter.c_str());
    ImGui::SetNextItemWidth(120);
    if (ImGui::InputText("filter", filter, sizeof(filter), ImGuiInputTextFlags_EnterReturnsTrue)) {
        map.midiFilter = filter;
        ioChanged = true;
    }
    ImGui::SameLine();
    if (status.midiOpen) {
        ImGui::TextDisabled("%zu source(s), %llu msgs", status.midiSources.size(),
                            static_cast<unsigned long long>(status.midi.messages));
    } else {
        ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.3f, 1.0f), "%s", status.midiError.empty() ? "closed" : status.midiError.c_str());
    }
    // ---- feedback + tempo source ----
    ioChanged |= ImGui::Checkbox("OSC feedback", &map.feedbackEnabled);
    ImGui::SameLine();
    char host[64];
    std::snprintf(host, sizeof(host), "%s", map.feedbackHost.c_str());
    ImGui::SetNextItemWidth(120);
    if (ImGui::InputText("host", host, sizeof(host), ImGuiInputTextFlags_EnterReturnsTrue)) {
        map.feedbackHost = host;
        ioChanged = true;
    }
    ImGui::SameLine();
    int fport = map.feedbackPort;
    ImGui::SetNextItemWidth(70);
    if (ImGui::InputInt("fb port", &fport, 0, 0, ImGuiInputTextFlags_EnterReturnsTrue)) {
        map.feedbackPort = static_cast<std::uint16_t>(std::clamp(fport, 0, 65535));
        ioChanged = true;
    }
    ImGui::SameLine();
    if (status.feedbackOpen) {
        ImGui::TextDisabled("sent %llu", static_cast<unsigned long long>(status.feedbackSent));
    } else if (!status.feedbackError.empty()) {
        ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.3f, 1.0f), "%s", status.feedbackError.c_str());
    }
    if (engine.liveTempo()) { // ADR-3359: live there is nothing to choose; say what is driving
        ImGui::Text("tempo source: %s", engine.midiClockActive() ? "MIDI clock" : "transport");
        ImGui::SameLine();
        ImGui::TextDisabled("%.1f BPM, %llu clock msgs", engine.resolvedTempo().second,
                            static_cast<unsigned long long>(status.clockMessages));
    } else {
        int tempo = engine.tempoSource() == app::TempoSource::MidiClock ? 1 : 0;
        static const char* tempoNames[] = {"analysis", "MIDI clock"};
        ImGui::SetNextItemWidth(110);
        if (ImGui::Combo("tempo source", &tempo, tempoNames, 2)) {
            engine.setTempoSource(tempo == 1 ? app::TempoSource::MidiClock : app::TempoSource::Analysis);
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%s, %llu clock msgs", engine.midiClockActive() ? "MIDI clock active" : "analyzer tempo",
                            static_cast<unsigned long long>(status.clockMessages));
    }
    if (ioChanged) {
        hub.applyIo();
    }
    ImGui::Separator();

    // ---- learn ----
    // ADR-1700: MIDI is learned, listed and edited in the MIDI panel, which keeps the scene's defaults apart from the
    // performer's own mappings. This tab keeps OSC's.
    ImGui::Text("MIDI: %zu default, %zu own, %zu rig mapping(s); applied %llu, unmatched %llu", map.midi.size(),
                map.midiUser.size(), map.midiRig.size(),
                static_cast<unsigned long long>(status.applied), static_cast<unsigned long long>(status.unmatched));
    ImGui::SameLine();
    if (ImGui::SmallButton("Open MIDI panel")) {
        if (bool* open = layout_.slot("MIDI"); open != nullptr) {
            *open = true;
            ImGui::SetWindowFocus("MIDI");
        }
    }
    ImGui::Separator();
    ImGui::TextUnformatted("OSC learn: last received");
    if (const auto& o = hub.lastOsc()) {
        ImGui::Text("OSC %s (%zu args)%s", o->address.c_str(), o->args.size(),
                    o->hasNumber(0) ? fmt::format(" = {:.3f}", static_cast<double>(o->number(0))).c_str() : "");
    } else {
        ImGui::TextDisabled("OSC: nothing yet");
    }
    std::vector<const char*> targets;
    targets.push_back("(signal only)");
    for (const auto* p : engine.params().ordered()) {
        if (p->flags().modulatable) {
            targets.push_back(p->path().c_str());
        }
    }
    learnTarget_ = std::clamp(learnTarget_, 0, static_cast<int>(targets.size()) - 1);
    ImGui::SetNextItemWidth(120);
    ImGui::InputText("signal", learnSignal_, sizeof(learnSignal_));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(200);
    ImGui::Combo("##learntarget", &learnTarget_, targets.data(), static_cast<int>(targets.size()));
    ImGui::SameLine();
    ImGui::Checkbox("event", &learnAsEvent_);
    const std::string parameter = learnTarget_ > 0 ? targets[static_cast<std::size_t>(learnTarget_)] : "";
    if (ImGui::Button("Bind last OSC")) {
        if (!hub.bindLastOsc(learnSignal_, parameter, learnAsEvent_)) {
            status_ = "no OSC message received yet";
        }
    }
    ImGui::Separator();

    // ---- bindings ----
    ImGui::Text("OSC bindings: %zu", map.osc.size());
    auto targetEditor = [&](control::BindingTarget& t) {
        char sig[64];
        std::snprintf(sig, sizeof(sig), "%s", t.signal.c_str());
        ImGui::SetNextItemWidth(90);
        if (ImGui::InputText("signal", sig, sizeof(sig))) {
            t.signal = sig;
        }
        ImGui::SameLine();
        int current = 0;
        for (int i = 1; i < static_cast<int>(targets.size()); ++i) {
            if (t.parameter == targets[static_cast<std::size_t>(i)]) {
                current = i;
            }
        }
        ImGui::SetNextItemWidth(170);
        if (ImGui::Combo("param", &current, targets.data(), static_cast<int>(targets.size()))) {
            t.parameter = current > 0 ? targets[static_cast<std::size_t>(current)] : "";
        }
        if (!t.parameter.empty()) {
            ImGui::SameLine();
            float range[2] = {t.min, t.max};
            ImGui::SetNextItemWidth(110);
            if (ImGui::DragFloat2("range", range, 0.01f)) {
                t.min = range[0];
                t.max = range[1];
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(40);
            ImGui::InputInt("comp", &t.component, 0, 0);
            t.component = std::clamp(t.component, -1, 3);
        }
    };
    int removeOsc = -1;
    for (std::size_t i = 0; i < map.osc.size(); ++i) {
        auto& b = map.osc[i];
        ImGui::PushID(1000 + static_cast<int>(i));
        char addr[128];
        std::snprintf(addr, sizeof(addr), "%s", b.address.c_str());
        ImGui::SetNextItemWidth(160);
        if (ImGui::InputText("OSC", addr, sizeof(addr))) {
            b.address = addr;
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(40);
        ImGui::InputInt("arg", &b.argIndex, 0, 0);
        b.argIndex = std::clamp(b.argIndex, 0, 15);
        ImGui::SameLine();
        ImGui::Checkbox("event", &b.event);
        ImGui::SameLine();
        float in[2] = {b.inMin, b.inMax};
        ImGui::SetNextItemWidth(110);
        if (ImGui::DragFloat2("in", in, 0.5f)) {
            b.inMin = in[0];
            b.inMax = in[1];
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("x")) {
            removeOsc = static_cast<int>(i);
        }
        ImGui::Indent();
        targetEditor(b.target);
        ImGui::Unindent();
        ImGui::PopID();
    }
    if (removeOsc >= 0) {
        map.osc.erase(map.osc.begin() + removeOsc);
    }
    ImGui::TextDisabled("direct OSC: %s/param/<path> f, /signal/<ch> f, /pulse/<ch>, /preset/recall s, /transport/play",
                        map.oscPrefix.c_str());
}


void ControlPanel::drawOutputsTab(app::Engine& /*engine*/) {
    if (outputs == nullptr) {
        ImGui::TextDisabled("outputs unavailable");
        return;
    }
    const auto displays = platform::Window::displays();
    std::vector<std::string> displayLabels;
    std::vector<const char*> displayNames;
    for (const auto& d : displays) {
        displayLabels.push_back(fmt::format("{}: {} ({}x{} @ {:.0f} Hz{})", d.index, d.name, d.width, d.height,
                                            static_cast<double>(d.refreshRate), d.primary ? ", primary" : ""));
    }
    for (const auto& l : displayLabels) {
        displayNames.push_back(l.c_str());
    }
    newOutputDisplay_ = std::clamp(newOutputDisplay_, 0, std::max(0, static_cast<int>(displayNames.size()) - 1));
    ImGui::SetNextItemWidth(260);
    ImGui::Combo("##display", &newOutputDisplay_, displayNames.data(), static_cast<int>(displayNames.size()));
    ImGui::SameLine();
    ImGui::Checkbox("fullscreen", &newOutputFullscreen_);
    ImGui::SameLine();
    if (ImGui::Button("Add output") && !displays.empty()) {
        app::OutputDesc desc;
        desc.name = "output" + std::to_string(outputs->outputs().size() + 1);
        desc.display = displays[static_cast<std::size_t>(newOutputDisplay_)].index;
        desc.fullscreen = newOutputFullscreen_;
        if (auto r = outputs->add(desc); !r) {
            status_ = r.error().message;
        } else if (onOutputsChanged) {
            onOutputsChanged();
        }
    }
    ImGui::Separator();
    std::string removeName;
    bool changed = false;
    for (auto& out : outputs->outputs()) {
        auto& d = out->desc;
        ImGui::PushID(d.name.c_str());
        const bool open = ImGui::TreeNodeEx(d.name.c_str(), ImGuiTreeNodeFlags_DefaultOpen, "%s  display %d%s  %s%s", d.name.c_str(),
                                            d.display, d.fullscreen ? " fullscreen" : "", out->open() ? "open" : "closed",
                                            out->lastError.empty() ? "" : "  !");
        ImGui::SameLine(ImGui::GetContentRegionAvail().x - 24);
        if (ImGui::SmallButton("x")) {
            removeName = d.name;
        }
        if (open) {
            if (!out->lastError.empty()) {
                ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.3f, 1.0f), "%s", out->lastError.c_str());
            }
            changed |= ImGui::Checkbox("enabled", &d.enabled);
            ImGui::SameLine();
            changed |= ImGui::Checkbox("fullscreen", &d.fullscreen);
            ImGui::SameLine();
            changed |= ImGui::Checkbox("borderless", &d.borderless);
            ImGui::SameLine();
            changed |= ImGui::Checkbox("on top", &d.alwaysOnTop);
            ImGui::SetNextItemWidth(60);
            changed |= ImGui::InputInt("display", &d.display, 0, 0);
            ImGui::SameLine();
            int size[2] = {static_cast<int>(d.width), static_cast<int>(d.height)};
            ImGui::SetNextItemWidth(140);
            if (ImGui::InputInt2("size", size)) {
                d.width = static_cast<std::uint32_t>(std::clamp(size[0], 16, 16384));
                d.height = static_cast<std::uint32_t>(std::clamp(size[1], 16, 16384));
                changed = true;
            }
            // Mapping: crop, warp corners, blend, colour. Edits apply live (no reopen needed).
            auto& m = d.mapping;
            float crop[4] = {m.crop.x, m.crop.y, m.crop.w, m.crop.h};
            if (ImGui::DragFloat4("crop x y w h", crop, 0.002f, 0.0f, 1.0f)) {
                m.crop = {crop[0], crop[1], std::max(0.001f, crop[2]), std::max(0.001f, crop[3])};
            }
            static const char* cornerNames[] = {"top-left", "top-right", "bottom-right", "bottom-left"};
            for (int c = 0; c < 4; ++c) {
                float xy[2] = {m.corners[static_cast<std::size_t>(c)].x, m.corners[static_cast<std::size_t>(c)].y};
                ImGui::SetNextItemWidth(160);
                if (ImGui::DragFloat2(cornerNames[c], xy, 0.002f, -0.5f, 1.5f)) {
                    m.corners[static_cast<std::size_t>(c)] = {xy[0], xy[1]};
                }
            }
            float blend[4] = {m.blend.left, m.blend.right, m.blend.top, m.blend.bottom};
            if (ImGui::DragFloat4("blend l r t b", blend, 0.002f, 0.0f, 0.5f)) {
                m.blend = {blend[0], blend[1], blend[2], blend[3]};
            }
            ImGui::SetNextItemWidth(90);
            ImGui::DragFloat("blend gamma", &m.blendGamma, 0.01f, 0.1f, 5.0f);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(90);
            ImGui::DragFloat("brightness", &m.brightness, 0.01f, 0.0f, 4.0f);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(90);
            ImGui::DragFloat("gamma", &m.gamma, 0.01f, 0.2f, 4.0f);
            ImGui::Checkbox("flip X", &m.flipX);
            ImGui::SameLine();
            ImGui::Checkbox("flip Y", &m.flipY);
            ImGui::SameLine();
            if (ImGui::SmallButton("reset mapping")) {
                m = rendering::OutputMapping::identity();
            }
            ImGui::TextDisabled("%llu frames presented", static_cast<unsigned long long>(out->framesPresented));
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    if (!removeName.empty()) {
        outputs->remove(removeName);
        changed = true;
    }
    if (changed && onOutputsChanged) {
        onOutputsChanged();
    }
    ImGui::Separator();
    ImGui::TextUnformatted("Share");
    static const char* shareKinds[] = {"off", "syphon", "ndi"};
    ImGui::SetNextItemWidth(90);
    ImGui::Combo("##sharekind", &shareKind_, shareKinds, 3);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140);
    ImGui::InputText("name", shareName_, sizeof(shareName_));
    ImGui::SameLine();
    if (ImGui::Button("Apply") && onShare) {
        onShare(shareKinds[shareKind_], shareName_);
    }
    if (!shareStatus.empty()) {
        ImGui::TextWrapped("%s", shareStatus.c_str());
    }
}

void ControlPanel::noteCanvasDrawn() {
    if (canvas_.valid()) {
        canvasDrawnFrame_ = ImGui::GetFrameCount();
    }
}

bool ControlPanel::canvasDrawnThisFrame() const { return canvasDrawnFrame_ == ImGui::GetFrameCount(); }

} // namespace avgen::ui
