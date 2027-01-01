#include "app/project_package.hpp"
#include "ui/kit/level_meter.hpp"
#include "ui/live_tempo_row.hpp"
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
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/menu.hpp"

#include <SDL3/SDL_misc.h>
#include "ui/world_context_menu.hpp"
#include "ui/theme.hpp"
#include "ui/kit/controls.hpp"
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

// How long a change to the open-panel set waits before it reaches the disk. ImGui throttles its
// own ini the same way, and for the same reason: dragging down the View menu with the mouse held
// toggles items on the way past, and each of those should not be a file write.
constexpr double kLayoutSaveIntervalSeconds = 2.0;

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
                                   if (worldPreparing && rect.valid()) {
                                       drawWorldPreparing(rect);
                                   }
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

// ADR-3452: over a canvas whose world is not ready. It covers the picture, which would be another scene's.
void ControlPanel::drawWorldPreparing(const CanvasRect& image) {
    ImDrawList* list = ImGui::GetWindowDrawList();
    const char* note = "Loading";
    const ImVec2 size = ImGui::CalcTextSize(note);
    list->AddRectFilled(ImVec2(image.x, image.y), ImVec2(image.x + image.width, image.y + image.height),
                        IM_COL32(0, 0, 0, 255));
    list->AddText(ImVec2(image.x + (image.width - size.x) * 0.5f, image.y + (image.height - size.y) * 0.5f),
                  IM_COL32(200, 200, 200, 255), note);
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
            if (worldPreparing) {
                drawWorldPreparing(image);
            }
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
        std::vector<std::filesystem::path> shown;
        std::ranges::transform(recentProjects, std::back_inserter(shown), &app::package::shownItem);
        const std::vector<std::string> labels = ui::uniqueFileLabels(shown);
        for (std::size_t i = 0; i < recentProjects.size(); ++i) {
            const std::filesystem::path& recent = recentProjects[i];
            // By index, not by label: an id that repeats is a menu item that answers to the wrong click.
            ImGui::PushID(static_cast<int>(i));
            const std::string& label = i < labels.size() ? labels[i] : shown[i].filename().string();
            if (ImGui::MenuItem(label.c_str()) && onOpenRecent) {
                onOpenRecent(recent);
            }
            if (ImGui::IsItemHovered()) {
                tooltip("%s", shown[i].string().c_str());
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
        // The sequencer joins the editor's one undo stack rather than keeping its own; see the note
        // on `SequencePanel::edits`.
        sequence.edits = edits;
        sequence.draw(engine, true);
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
        kit::muted("This scene cannot hold a graph.", true);
        return;
    }
    graphEditor.onChanged = [comp] { comp->markGraphDirty(); };
    graphEditor.draw(comp->graph());
    if (!comp->graphWarnings().empty()) {
        ImGui::Separator();
        for (const std::string& warning : comp->graphWarnings()) {
            kit::cardNote(kit::Tone::Warning, warning);
        }
    }
}

void ControlPanel::drawWorldBuilderWindow(app::Engine& engine) {
    if (jobs == nullptr || builder == nullptr) {
        kit::muted("The World Builder is not available here.", true);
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
    if (kit::beginCombo("##output-preset", current.c_str())) {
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
    kit::muted(aspectLabel(output.width, output.height));
    if (ImGui::IsItemHovered()) {
        tooltip("The output's aspect ratio, derived from its width and height.");
    }

    int custom[2] = {static_cast<int>(pendingOutputWidth_), static_cast<int>(pendingOutputHeight_)};
    ImGui::SetNextItemWidth(150.0f);
    const bool edited = kit::typedPair("Its own size", custom);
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
        kit::cardNote(kit::Tone::Bad, fmt::format("{} It stays {} x {}.", outputError_, output.width, output.height));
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
    if (!rect.valid()) {
        return;
    }
    const float height = kit::overHeight();
    // Bottom-centred. The width has to be measured rather than predicted -- the bar is as wide as
    // whichever controls the current mode shows -- so this uses what the last frame came out at.
    // Before the first measurement the collapsed width is the better guess of the two: it is exact
    // when the bar is collapsed, and when it is not, one frame of a too-far-right bar is less
    // visible than one frame of a bar centred as though it had no width at all.
    const float measured = previewToolbarWidth_ > 0.0f ? previewToolbarWidth_ : height;
    const ToolbarOrigin origin = previewToolbarOrigin(rect, measured, height);
    const ImVec2 at(origin.x, origin.y);
    const char* wanted = nullptr; // the menu that was asked for: opened under the bar's own colours' end
    ImVec2 end = at;
    {
        kit::Over over(at);
        const kit::ButtonLook mark{.kind = kit::ButtonKind::Quiet, .size = kit::ButtonSize::View,
                                   .icon = preview.toolbar ? kit::icon::kChevronDown : kit::icon::kMonitor,
                                   .tooltip = preview.toolbar ? "Put these away" : "The output's shape, guides and viewpoint", .wordless = true};
        if (kit::button("Output preview###toolbar", mark)) {
            preview.toolbar = !preview.toolbar;
        }
        if (preview.toolbar) {
            drawPreviewControls(engine, wanted);
        }
        end = over.end();
    }
    previewToolbarWidth_ = end.x - at.x;
    drawPreviewMenus(engine, wanted);
}

// The bar's buttons, on its dark ground. A menu is opened by `drawPreviewMenus`, once the bar is done.
void ControlPanel::drawPreviewControls(app::Engine& engine, const char*& wanted) {
    const auto gap = [] { ImGui::SameLine(0.0f, 2.0f); };
    const auto apart = [] { ImGui::SameLine(0.0f, 14.0f); };
    const auto menu = [&](const char* id, const std::string& words, const char* tip, ImU32 ink = 0) {
        if (kit::button((words + "###" + id).c_str(),
                        {.kind = kit::ButtonKind::Quiet, .size = kit::ButtonSize::View, .after = kit::icon::kChevronDown, .tooltip = tip, .ink = ink})) {
            wanted = id;
        }
    };
    const auto toggle = [](const char* words, bool& on, const char* tip) {
        if (kit::button(words, {.kind = kit::ButtonKind::Quiet, .size = kit::ButtonSize::View, .tooltip = tip, .on = on})) {
            on = !on;
        }
    };
    const auto say = [](const std::string& words, ImU32 colour, const char* tip) {
        const ImVec2 from = ImGui::GetCursorScreenPos();
        const float tall = kit::metrics().fieldHeight;
        kit::textAt(ImGui::GetWindowDrawList(), from.x, from.y + tall * 0.5f, words, colour);
        ImGui::Dummy(ImVec2(ImGui::CalcTextSize(words.c_str()).x, tall));
        if (ImGui::IsItemHovered()) {
            ui::tooltip("%s", tip);
        }
    };
    const Palette& p = palette();
    gap();
    menu("view-mode", previewViewModeLabel(preview.mode),
         "Workspace: the world fills the viewport, at the viewport's own shape.\nOutput Frame: the world in the shape of the output, as it will be "
         "rendered.\nPreview: the same without the editor's marks.");
    const app::RenderSettings* out = renderSettings;
    if (preview.showsOutputFrame() && out != nullptr) {
        gap();
        menu("output-size", fmt::format("{} x {}  {}", out->width, out->height, aspectLabel(out->width, out->height)),
             "The size of the output, the same setting as in Render. It belongs to the project.");
        gap();
        menu("zoom", zoomLabel(preview.zoom, previewFrame_.fittedScale),
             "How large the frame is shown. 100% is one pixel of the output on one of the screen's.");
        gap();
        menu("quality", previewQualityLabel(preview.quality), "How many pixels the frame is drawn with, whatever size it is shown at");
        // ---- what is actually happening, said out loud (spec §8.1) ----
        apart();
        if (previewResizing) {
            say("Changing size...", p.processing, "The picture is being made at its new size");
        } else if (previewRender_.width == 0) {
            say("No picture yet", p.textMuted, "Nothing has been drawn at this size yet");
        } else {
            say(previewRender_.describe(out->width, out->height), previewRender_.nativeOutput ? p.success : p.warning,
                "What the picture on screen was drawn at.\n\nThe framing is the render's. A render can be smoother and shows more in the distance; "
                "\"Same as the render\" in Render shows that here too.");
        }
        if (!previewRender_.aspectMatches) {
            apart();
            say("The framing differs", p.error, "The output is larger than this Mac can draw at once, so this is not the final framing. A smaller output fixes it.");
        }
        apart();
        const std::string safe = fmt::format("The areas that are safe for titles ({:.0f}%) and for action ({:.0f}%). Never in a render.",
                                             static_cast<double>(preview.guides.safe.titleFraction) * 100.0,
                                             static_cast<double>(preview.guides.safe.actionFraction) * 100.0);
        toggle("Safe areas", preview.guides.safeAreas, safe.c_str());
        gap();
        toggle("Thirds", preview.guides.thirds, "Lines at the thirds. Never in a render.");
        gap();
        toggle("Centre", preview.guides.centreCross, "A cross in the middle. Never in a render.");
        gap();
        menu("outside", fmt::format("Outside: {}", outsideFrameName(preview.outside)), "What the viewport looks like outside the frame. Never in a render.");
    }
    // ---- what the viewport is looking through (ADR-391) -----------------------------------------
    //
    // The state has to be visible, and leaving it must not be a gesture you have to know about: this is the one control that
    // says which of the two, the viewport's own viewpoint or the film's camera, is on screen. Always shown.
    if (scene::Composition* comp = engine.composition(); comp != nullptr && preview.showsOutputFrame()) {
        apart();
        const scene::ViewportView view = viewportView;
        const bool film = viewportViewForced || view.showsFilm();
        std::string label = "Film camera";
        if (!film) {
            const scene::CameraRig* rig = comp->cameraDirection().find(view.camera);
            label = view.mode == scene::ViewportCamera::Editor ? "Editor viewpoint" : rig != nullptr ? "Through: " + rig->name : "Through: (gone)";
        }
        const std::string& name = comp->activeCamera().name;
        const std::string camera = name.empty() ? std::string("the main camera") : name;
        const std::string tip =
            viewportViewForced ? "The viewport shows the film because " + (viewportViewNote.empty() ? std::string("something else is watching it") : viewportViewNote) +
                                     ".\nYour choice comes back when it does."
            : film ? "The viewport shows " + camera + ", the camera this project renders. Moving the view here moves that camera and sets the Director aside."
                   : "The viewport is yours: nothing you do here changes the camera or the render.\nThe film is on " + camera + ".";
        menu("viewport-view", label, tip.c_str(), viewportViewForced ? p.warning : film ? 0 : p.success);
        gap();
        say(previewCameraLabel, p.textMuted, "The camera this picture was drawn through. A render always uses the film's.");
    }
    if (preview.showsOutputFrame()) {
        gap();
        const bool full = preview.fullscreen;
        if (kit::button("Full window", {.kind = kit::ButtonKind::Quiet, .size = kit::ButtonSize::View, .icon = kit::icon::kFill,
                                        .tooltip = full ? "Bring the panels back (Esc)" : "Close the panels and give the viewport the whole window (Esc brings them back)",
                                        .wordless = true, .on = full})) {
            setFullscreenPreview(!full);
        }
    }
    if (preview.fullscreen && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        setFullscreenPreview(false);
    }
}

void ControlPanel::drawPreviewMenus(app::Engine& engine, const char* wanted) {
    if (wanted != nullptr) {
        ImGui::OpenPopup(wanted);
    }
    if (const kit::MenuLook look; ImGui::BeginPopup("view-mode")) {
        for (const auto mode : {PreviewViewMode::Workspace, PreviewViewMode::OutputFrame, PreviewViewMode::OutputPreview}) {
            if (ImGui::MenuItem(previewViewModeLabel(mode), nullptr, mode == preview.mode)) {
                preview.mode = mode;
            }
        }
        ImGui::EndPopup();
    }
    if (const kit::MenuLook look; ImGui::BeginPopup("output-size")) {
        if (renderSettings != nullptr) {
            static_cast<void>(drawOutputResolutionControls(*renderSettings));
        }
        ImGui::EndPopup();
    }
    if (const kit::MenuLook look; ImGui::BeginPopup("zoom")) {
        if (ImGui::MenuItem("Fit", nullptr, preview.zoom.fit)) {
            preview.zoom.fit = true;
            preview.panX = 0.0f;
            preview.panY = 0.0f;
        }
        for (const float stop : zoomStops()) {
            const std::string label = fmt::format("{:.0f}%", static_cast<double>(stop) * 100.0);
            if (ImGui::MenuItem(label.c_str(), nullptr, !preview.zoom.fit && preview.zoom.scale == stop)) {
                preview.zoom.fit = false;
                preview.zoom.scale = stop;
            }
        }
        ImGui::EndPopup();
    }
    if (const kit::MenuLook look; ImGui::BeginPopup("quality")) {
        for (const auto q : {PreviewQuality::Half, PreviewQuality::Realtime, PreviewQuality::Native}) {
            if (ImGui::MenuItem(previewQualityLabel(q), nullptr, q == preview.quality)) {
                preview.quality = q;
            }
        }
        ImGui::EndPopup();
    }
    if (const kit::MenuLook look; ImGui::BeginPopup("outside")) {
        for (const auto o : {OutsideFrame::Show, OutsideFrame::Dim, OutsideFrame::Hide}) {
            std::string name = outsideFrameName(o);
            name[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
            if (ImGui::MenuItem(name.c_str(), nullptr, o == preview.outside)) {
                preview.outside = o;
            }
        }
        ImGui::EndPopup();
    }
    scene::Composition* comp = engine.composition();
    if (const kit::MenuLook look; comp != nullptr && ImGui::BeginPopup("viewport-view")) {
        const scene::ViewportView view = viewportView;
        if (ImGui::MenuItem("Editor viewpoint", nullptr, view.mode == scene::ViewportCamera::Editor)) {
            if (onViewportView) {
                onViewportView({scene::ViewportCamera::Editor, scene::kNoCamera});
            }
            setStatus("The viewport is the editor's viewpoint: flying it changes nothing the project renders");
        }
        if (ImGui::MenuItem("The film's camera", nullptr, view.showsFilm())) {
            if (onViewportView) {
                onViewportView({});
            }
            setStatus("The viewport shows the film's camera");
        }
        ImGui::Separator();
        for (const scene::CameraRig& rig : comp->cameraDirection().cameras) {
            const bool on = view.mode == scene::ViewportCamera::Through && view.camera == rig.id;
            if (ImGui::MenuItem(("Through " + rig.name).c_str(), nullptr, on)) {
                if (onViewportView) {
                    onViewportView({scene::ViewportCamera::Through, rig.id});
                }
                setStatus("Looking through " + rig.name + "; the film is unchanged");
            }
        }
        ImGui::EndPopup();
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
    if (pinned != nullptr && pinned[0] != '\0') {
        const std::string_view want(pinned);
        if (want == "environment") {
            world.select(WorldSelection{WorldSelection::Kind::Environment, ""});
        } else if (want == "camera") {
            world.select(WorldSelection{WorldSelection::Kind::Camera, ""});
        } else if (want.starts_with("node:") && world.selection().name != want.substr(5)) {
            world.select(WorldSelection{WorldSelection::Kind::Node, std::string(want.substr(5))});
        }
        world.page = WorldPanel::Page::Values;
        world.scrollToEffects = true;
    }
    world.draw(engine, editor);
}

void ControlPanel::addNodeByHand(app::Engine& engine, scene::CompositionNode node) {
    editor.history().push(measuredEdit(engine, "Add " + node.name, [&] {
        if (auto r = engine.addNode(std::move(node)); !r) {
            status_ = r.error().message;
        }
    }));
}

void ControlPanel::noteCanvasDrawn() {
    if (canvas_.valid()) {
        canvasDrawnFrame_ = ImGui::GetFrameCount();
    }
}

bool ControlPanel::canvasDrawnThisFrame() const { return canvasDrawnFrame_ == ImGui::GetFrameCount(); }

} // namespace avgen::ui
