// Studio E2E: the Inspect workspace as a whole (ADR-2750..): the tab groups, framing, flying, docking and 3D notes.
// Each test uses real input through the application's own input path and checks what happened in Studio, not pixels.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "ui/studio/store.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <cmath>
#include <map>
#include <imgui_internal.h>

namespace avgen::app::e2e {

namespace {

constexpr const char* kAssetsPanel = "###inspect.assets";
constexpr const char* kStemsPanel = "###inspect.stems";
constexpr const char* kOutline = "###inspect.outline";
constexpr const char* kCanvas = "###inspect.canvas";

float distance3(const std::array<float, 3>& a, const std::array<float, 3>& b) {
    const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return std::sqrt(x * x + y * y + z * z);
}

std::string nodeOfRow(const std::string& rowLabel) {
    std::string n = rowLabel.substr(0, rowLabel.size() - 5);
    if (const auto p = n.find("  ("); p != std::string::npos) {
        n.resize(p);
    }
    return n;
}

// An object row in the outline whose node has bounds worth framing, away from where the viewport looks now.
StepResult pickFramableRow(Driver& d) {
    std::map<std::string, int> seen;
    std::vector<std::string> order;
    for (const Item& it : d.items().items()) {
        if (ui::e2e::windowMatches(it.window, it.rootWindow, kOutline) && it.reachable() && it.label.size() > 5 &&
            it.label.compare(it.label.size() - 5, 5, "##row") == 0) {
            if (seen[it.label]++ == 0) {
                order.push_back(it.label);
            }
        }
    }
    const Driver::Pose pose = d.viewportPose();
    std::string best;
    float bestFar = -1.0f;
    for (const std::string& l : order) {
        if (seen[l] != 1) {
            continue;
        }
        const std::string node = nodeOfRow(l);
        // Not a text label: a click at its centre can fall between two letters, which are all that can be picked.
        if (node.size() > 5 && node.compare(node.size() - 5, 5, "Label") == 0) {
            continue;
        }
        const Driver::Sphere s = d.nodeSphere(node);
        if (!s.ok || s.radius < 0.05f) {
            continue;
        }
        // Prefer the one the camera is looking furthest from: framing it has to move the camera a lot.
        const float far = distance3(pose.target, s.centre);
        if (far > bestFar) {
            bestFar = far;
            best = l;
        }
    }
    if (best.empty()) {
        return StepResult::fail(fmt::format("the outline shows no object row with bounds ({} rows seen)", order.size()));
    }
    d.vars["row"] = best;
    return StepResult::done(best);
}

// The camera looks at the node and stands at a sensible distance: the sphere fills a good share of the view.
std::optional<std::string> framedOn(Driver& d, const std::string& node) {
    const Driver::Sphere s = d.nodeSphere(node);
    if (!s.ok) {
        return fmt::format("\"{}\" has no bounds", node);
    }
    const Driver::Pose p = d.viewportPose();
    const float off = distance3(p.target, s.centre);
    const float dist = distance3(p.eye, s.centre);
    if (off > std::max(0.1f * s.radius, 0.05f)) {
        return fmt::format("the camera is not looking at \"{}\": its target is {:.2f} m from the object's centre "
                           "(object radius {:.2f} m)",
                           node, off, s.radius);
    }
    if (dist < s.radius * 0.9f || dist > s.radius * 12.0f) {
        return fmt::format("the camera is {:.2f} m from \"{}\" (radius {:.2f} m): not a sensible framing distance", dist,
                           node, s.radius);
    }
    return std::nullopt;
}

// Whether the named panel is the front tab of its dock node.
bool isFrontTab(const char* panel) {
    ImGuiContext* g = ImGui::GetCurrentContext();
    if (g == nullptr) {
        return false;
    }
    for (ImGuiWindow* w : g->Windows) {
        if (w->WasActive && !w->Hidden && ui::e2e::windowMatches(w->Name, w->RootWindow ? w->RootWindow->Name : "", panel)) {
            return w->DockNode == nullptr || w->DockTabIsVisible;
        }
    }
    return false;
}

Query partOfId(std::string window, std::string part, int index = 0) {
    Query q;
    q.window = std::move(window);
    q.label = std::move(part);
    q.fullLabel = true;
    q.exact = false;
    q.index = index;
    return q;
}

int cameraRowCount(Driver& d) {
    int n = 0;
    for (const Item& it : d.items().items()) {
        if (ui::e2e::windowMatches(it.window, it.rootWindow, kOutline) && it.label.find("##camera") != std::string::npos &&
            it.label.find("###cameras") == std::string::npos) {
            ++n;
        }
    }
    return n;
}

// Steps that leave the outline's camera row selected (adding a camera at the viewpoint when the project has none), with
// the camera's name in vars["camName"].
T& withCameraSelected(T& t) {
    t.step("a camera at the viewpoint", [](Driver& d) {
                if (cameraRowCount(d) > 1) {
                    return StepResult::done("the project already has an authored camera");
                }
                return d.click(partOfId(kOutline, "###cameras"), 1);
            })
            .step("add it", [](Driver& d) {
                if (cameraRowCount(d) > 1) {
                    return StepResult::done();
                }
                if (d.phase() == 0 && !d.present(in("##Popup_", "Add Camera at the Viewpoint"))) {
                    return StepResult::running("the menu");
                }
                return d.click(in("##Popup_", "Add Camera at the Viewpoint"));
            }, 15.0)
            .frames("the camera is added", 10)
            .step("open the Cameras list", [](Driver& d) {
                for (const Item& it : d.items().items()) {
                    if (ui::e2e::windowMatches(it.window, it.rootWindow, kOutline) &&
                        it.label.find("##camera") != std::string::npos && it.label.find("###cameras") == std::string::npos) {
                        return StepResult::done();
                    }
                }
                return d.click(partOfId(kOutline, "###cameras"));
            })
            .frames("open", 6)
            .step("the camera's row", [](Driver& d) {
                for (const Item& it : d.items().items()) {
                    if (ui::e2e::windowMatches(it.window, it.rootWindow, kOutline) &&
                        it.label.find("##camera") != std::string::npos && it.label.find("###cameras") == std::string::npos) {
                        d.vars["cam"] = it.label;
                        d.vars["camName"] = it.label.substr(0, it.label.find("##camera"));
                    }
                }
                if (d.vars["cam"].empty()) {
                    return StepResult::fail("no camera row");
                }
                return StepResult::done(d.vars["cam"]);
            })
            .step("select it", [](Driver& d) { return d.click(byId(kOutline, d.vars["cam"])); })
            .frames("the Inspector follows", 8);
    return t;
}

StepResult goInspect(Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); }

} // namespace

// Steps that leave one scene note made with the Note tool on an object the camera was framed on: the object's row in
// vars["row"], the note's id in vars["noteId"].
T& withSceneNote(T& t, bool cleanView = false) {
    t.step("no notes from an earlier case, the Note tool off", [cleanView](Driver& d) {
            d.clearNotes();
            d.setCleanView(cleanView); // the owner keeps the clean view on: a note is taken with it on
            return StepResult::done();
        })
        .step("an object row", pickFramableRow)
        .step("click it", [](Driver& d) { return d.click(byId(kOutline, d.vars["row"])); })
        .frames("the camera arrives", 60)
        .step("point at the picture", [](Driver& d) {
            const auto c = d.canvasCentre();
            return d.moveTo(c[0], c[1]);
        })
        .key("the Note tool (N)", "N")
        .frames("tool on", 4)
        .step("click the object with the Note tool", [](Driver& d) {
            const auto at = d.screenPointOf(nodeOfRow(d.vars["row"]));
            if (!at) {
                return StepResult::fail("the object is not in the picture to put a note on");
            }
            return d.clickAt((*at)[0], (*at)[1]);
        })
        .frames("the field opens", 6)
        .step("type the note", [](Driver& d) { return d.typeText("move this left"); })
        .key("Enter adds it", "Enter")
        .frames("the note is added", 10)
        .check("a scene note was made", [](Driver& d) -> std::optional<std::string> {
            const Driver::SceneNote n = d.newestSceneNote();
            if (!n.ok) {
                return fmt::format("the note has no world anchor ({} live note(s)): it is a mark on the screen, not on the scene",
                                   n.live);
            }
            d.vars["noteId"] = n.id;
            return std::nullopt;
        });
    return t;
}

void addInspectTests(std::vector<TestDef>& out) {
    out.push_back(T("inspect.assets-tab-first", "inspect", "Inspect opens with the Assets tab in front, not Stems")
                      .screen("Inspect > bottom tab group")
                      .component("dock layout")
                      .expect("on a fresh Inspect layout the tab group holding Assets and Stems shows Assets")
                      .tag("smoke")
                      .step("project", needProject, 20.0)
                      .step("go to Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
                      .step("View > Reset This Workspace",
                            [](Driver& d) { return openMenuItem(d, "View", "Reset This Workspace"); })
                      .frames("relayout", 20)
                      .check("Assets is in front", [](Driver&) -> std::optional<std::string> {
                          if (!isFrontTab(kAssetsPanel)) {
                              return std::string("after a layout reset the Assets tab is not the front tab");
                          }
                          if (isFrontTab(kStemsPanel)) {
                              return std::string("Stems is in front of Assets");
                          }
                          return std::nullopt;
                      })
                      .take());

    out.push_back(
        T("inspect.outline-click-frames", "inspect", "A click on an outline row selects the object and frames the camera on it")
            .screen("Inspect > Outline, Viewport")
            .component("outline rows, viewport camera")
            .expect("after one click on an object's row it is selected, and the viewport camera looks at it from a "
                    "distance that shows it")
            .tag("smoke")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("free viewpoint", [](Driver& d) {
                d.setViewportMode("editor");
                return StepResult::done();
            })
            .frames("settle", 20)
            .step("an object row", pickFramableRow)
            .step("click it", [](Driver& d) { return d.click(byId(kOutline, d.vars["row"])); })
            .frames("the camera glides there", 60)
            .check("it is selected",
                   [](Driver& d) -> std::optional<std::string> {
                       const std::string name = nodeOfRow(d.vars["row"]);
                       if (!d.store().workspace.project.selection.contains(name)) {
                           return fmt::format("clicking \"{}\" did not select it", name);
                       }
                       return std::nullopt;
                   })
            .check("the camera framed it", [](Driver& d) { return framedOn(d, nodeOfRow(d.vars["row"])); })
            .capture("inspect-outline-click-frames")
            .take());

    out.push_back(
        T("inspect.viewport-click-selects-and-frames", "inspect", "A click on an object in the viewport selects and frames it")
            .screen("Inspect > Viewport")
            .component("viewport pick, viewport camera")
            .expect("after the camera has moved away from an object, one click on it in the picture selects it and the "
                    "camera frames it")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("free viewpoint", [](Driver& d) {
                d.setViewportMode("editor");
                return StepResult::done();
            })
            .frames("settle", 20)
            .step("an object row", pickFramableRow)
            .step("click it (to look at it)", [](Driver& d) { return d.click(byId(kOutline, d.vars["row"])); })
            .frames("the camera arrives", 80)
            .step("nothing selected", [](Driver& d) {
                d.store().clearSelection();
                return StepResult::done();
            })
            .step("point at the picture", [](Driver& d) {
                const auto c = d.canvasCentre();
                return d.moveTo(c[0], c[1] + 1.0f);
            })
            .step("back away with Down", [](Driver& d) { return d.holdKey("Down", 8); })
            .frames("settle", 6)
            .step("click the object in the picture",
                  [](Driver& d) {
                      const auto at = d.screenPointOf(nodeOfRow(d.vars["row"]));
                      if (!at) {
                          return StepResult::fail("the object is not in the picture to click");
                      }
                      return d.clickAt((*at)[0], (*at)[1]);
                  })
            .frames("the pick, then the glide", 80)
            .check("something under the click is selected",
                   [](Driver& d) -> std::optional<std::string> {
                       // The click lands on whatever is nearest the camera at that pixel (a label may sit in front of
                       // its frame), so the test asks for a selection, not for one particular node.
                       const auto& ref = d.store().workspace.project.selection.primaryRef();
                       if (ref.kind != ui::SelectionRef::Kind::Node || ref.name.empty()) {
                           return std::string("a click on an object in the viewport selected nothing");
                       }
                       d.vars["picked"] = ref.name;
                       return std::nullopt;
                   })
            .check("the camera framed it", [](Driver& d) { return framedOn(d, d.vars["picked"]); })
            .take());

    out.push_back(
        T("inspect.fly-keys", "inspect", "Up moves the camera forward; arrows in a text field do not")
            .screen("Inspect > Viewport, Outline search")
            .component("keyboard fly-through")
            .expect("holding Up with the pointer on the viewport moves the camera along its view; the same key pressed into "
                    "the outline search leaves the camera where it is")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("free viewpoint", [](Driver& d) {
                d.setViewportMode("editor");
                return StepResult::done();
            })
            .frames("settle", 20)
            .step("point at the picture", [](Driver& d) {
                const auto c = d.canvasCentre();
                return d.moveTo(c[0], c[1]);
            })
            .step("note the camera", [](Driver& d) {
                const auto p = d.viewportPose();
                d.setNum("ex", p.eye[0]);
                d.setNum("ey", p.eye[1]);
                d.setNum("ez", p.eye[2]);
                return StepResult::done();
            })
            .step("hold Up", [](Driver& d) { return d.holdKey("Up", 15); })
            .frames("settle", 4)
            .check("the camera moved",
                   [](Driver& d) -> std::optional<std::string> {
                       const auto p = d.viewportPose();
                       const std::array<float, 3> before{static_cast<float>(d.num("ex")), static_cast<float>(d.num("ey")),
                                                         static_cast<float>(d.num("ez"))};
                       if (distance3(p.eye, before) < 0.05f) {
                           return std::string("holding Up over the viewport did not move the camera");
                       }
                       return std::nullopt;
                   })
            .step("note the camera again", [](Driver& d) {
                const auto p = d.viewportPose();
                d.setNum("ex", p.eye[0]);
                d.setNum("ey", p.eye[1]);
                d.setNum("ez", p.eye[2]);
                return StepResult::done();
            })
            .type("type into the outline search", byId(kOutline, "##outline-search"), "wasdqe")
            .step("hold Up in the field", [](Driver& d) { return d.holdKey("Up", 10); })
            .frames("settle", 4)
            .check("the camera stayed",
                   [](Driver& d) -> std::optional<std::string> {
                       const auto p = d.viewportPose();
                       const std::array<float, 3> before{static_cast<float>(d.num("ex")), static_cast<float>(d.num("ey")),
                                                         static_cast<float>(d.num("ez"))};
                       if (distance3(p.eye, before) > 0.01f) {
                           return fmt::format("typing in the search field moved the camera by {:.2f} m",
                                              distance3(p.eye, before));
                       }
                       return std::nullopt;
                   })
            .step("clear the search", [](Driver& d) { return d.type(byId(kOutline, "##outline-search"), "", true); })
            .key("leave the field", "Escape")
            .take());

    out.push_back(
        T("inspect.redock-keeps-rendering", "inspect", "Moving a panel next to the viewport leaves the scene rendering")
            .screen("Inspect > Viewport")
            .component("dock layout, render target")
            .expect("after the Outline's tab is dragged onto the Viewport, the Viewport still shows a lit picture and the "
                    "picture still changes when the camera moves")
            .tag("real-input")
            .tag("layout")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("free viewpoint", [](Driver& d) {
                d.setViewportMode("editor");
                return StepResult::done();
            })
            .frames("settle", 30)
            .step("the picture before", [](Driver& d) {
                const auto s = d.pictureStats();
                if (!s.ok) {
                    return StepResult::fail("cannot read the world picture");
                }
                d.setNum("mean0", s.mean);
                return StepResult::done(fmt::format("mean {:.3f}", s.mean));
            })
            .step("drag the Outline's tab onto the Viewport",
                  [](Driver& d) {
                      if (d.phase() == 0) {
                          ImGuiWindow* panel = nullptr;
                          std::string why;
                          ImGuiDockNode* node = panelDockNode(kOutline, &panel, &why);
                          if (node == nullptr || node->TabBar == nullptr) {
                              return StepResult::fail("the Outline has no tab to drag: " + why);
                          }
                          for (const ImGuiTabItem& t : node->TabBar->Tabs) {
                              if (t.Window == panel) {
                                  d.setNum("_tx", node->TabBar->BarRect.Min.x + t.Offset + t.Width * 0.5f);
                                  d.setNum("_ty", (node->TabBar->BarRect.Min.y + node->TabBar->BarRect.Max.y) * 0.5f);
                              }
                          }
                      }
                      const auto c = d.canvasCentre();
                      return d.drag(static_cast<float>(d.num("_tx")), static_cast<float>(d.num("_ty")), c[0], c[1], 14);
                  },
                  20.0)
            .frames("the layout settles", 40)
            .check("the Viewport is still shown", [](Driver& d) -> std::optional<std::string> {
                if (!d.windowOpen(kCanvas)) {
                    return std::string("after the re-dock the Viewport window is not shown (it is behind another tab or gone)");
                }
                return std::nullopt;
            })
            .check("the picture is lit", [](Driver& d) -> std::optional<std::string> {
                const auto s = d.pictureStats();
                if (!s.ok || s.mean < 0.002) {
                    return fmt::format("after the re-dock the scene picture is {} (mean brightness {:.4f})",
                                       s.ok ? "black" : "unreadable", s.mean);
                }
                return std::nullopt;
            })
            .step("the picture now", [](Driver& d) {
                d.vars["hash0"] = std::to_string(d.pictureStats().hash);
                return StepResult::done();
            })
            .step("fly: point at the viewport", [](Driver& d) {
                const auto c = d.canvasCentre();
                return d.moveTo(c[0], c[1]);
            })
            .step("hold Right", [](Driver& d) { return d.holdKey("Right", 25); })
            .frames("render", 10)
            .check("the picture changed with the camera", [](Driver& d) -> std::optional<std::string> {
                if (std::to_string(d.pictureStats().hash) == d.vars["hash0"]) {
                    return std::string("the camera moved but the scene picture did not change: the viewport is not rendering");
                }
                return std::nullopt;
            })
            .cleanup("reset the layout", [](Driver& d) { return openMenuItem(d, "View", "Reset This Workspace"); })
            .take());
    out.push_back(
        withCameraSelected(T("inspect.look-through-camera", "inspect", "A camera's Look through button puts the viewport behind that camera")
            .screen("Inspect > Inspector, Viewport")
            .component("camera inspector, viewport viewpoint")
            .expect("with a camera selected, Look through makes the viewport's position, direction and lens the "
                    "camera's, the picture changes, and Escape returns to the free camera")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("free viewpoint", [](Driver& d) {
                d.setViewportMode("editor");
                return StepResult::done();
            })
            .frames("settle", 20))
            .step("point at the picture", [](Driver& d) {
                const auto c = d.canvasCentre();
                return d.moveTo(c[0], c[1]);
            })
            .step("fly away from the camera (Down)", [](Driver& d) { return d.holdKey("Down", 20); })
            .step("fly away higher", [](Driver& d) { return d.holdKey("E", 20); })
            .frames("render", 8)
            .step("the picture before", [](Driver& d) {
                d.vars["hash0"] = std::to_string(d.pictureStats().hash);
                return StepResult::done();
            })
            .step("click Look through it", [](Driver& d) { return d.click(in("###inspect.inspector", "Look through it")); })
            .frames("the viewport switches", 20)
            .check("the viewport is behind the camera", [](Driver& d) -> std::optional<std::string> {
                const auto rig = d.rigPose(d.vars["camName"]);
                if (!rig.ok) {
                    return fmt::format("camera \"{}\" is not in the scene", d.vars["camName"]);
                }
                const auto pose = d.viewportPose();
                if (distance3(pose.eye, rig.eye) > 0.02f || distance3(pose.target, rig.target) > 0.05f) {
                    return fmt::format("after Look through the viewport is at ({:.2f}, {:.2f}, {:.2f}) looking at "
                                       "({:.2f}, {:.2f}, {:.2f}); camera \"{}\" is at ({:.2f}, {:.2f}, {:.2f}) looking at "
                                       "({:.2f}, {:.2f}, {:.2f})",
                                       pose.eye[0], pose.eye[1], pose.eye[2], pose.target[0], pose.target[1], pose.target[2],
                                       d.vars["camName"], rig.eye[0], rig.eye[1], rig.eye[2], rig.target[0], rig.target[1],
                                       rig.target[2]);
                }
                if (std::abs(d.viewportFovDegrees() - rig.fovDegrees) > 0.5f) {
                    return fmt::format("the viewport's lens is {:.1f} degrees; the camera's is {:.1f}", d.viewportFovDegrees(),
                                       rig.fovDegrees);
                }
                return std::nullopt;
            })
            .check("the picture changed", [](Driver& d) -> std::optional<std::string> {
                if (std::to_string(d.pictureStats().hash) == d.vars["hash0"]) {
                    return std::string("Look through left the picture exactly as it was");
                }
                return std::nullopt;
            })
            .capture("inspect-look-through")
            .key("Escape returns to the free camera", "Escape")
            .frames("settle", 6)
            .check("back on the editor viewpoint", [](Driver& d) -> std::optional<std::string> {
                if (d.viewportMode() != "editor") {
                    return fmt::format("after Escape the viewport is on '{}', not the free camera", d.viewportMode());
                }
                return std::nullopt;
            })
            .take());
    out.push_back(
        T("inspect.free-camera-ignores-orbit", "inspect", "A project whose camera orbits does not spin the Inspect viewport")
            .screen("Inspect > Viewport")
            .component("viewport camera")
            .expect("with the project's camera set to orbit (camera/orbitSpeed 0.31416) and the transport playing, the "
                    "viewport stays where it is until a fly key or a drag moves it, and stays where it was moved to")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("the project orbits", [](Driver& d) {
                if (!d.setProjectParam("camera/mode", 0.0f) || !d.setProjectParam("camera/orbitSpeed", 0.31416f)) {
                    return StepResult::fail("this project has no camera/orbitSpeed to set");
                }
                d.setPlaying(true);
                return StepResult::done();
            })
            .step("go to Inspect", goInspect)
            .step("the last session looked through the film camera, and a project is opened", [](Driver& d) {
                d.setViewportMode("film");
                d.projectJustOpened();
                return StepResult::done();
            })
            .frames("settle", 30)
            .check("the project opens on the free viewpoint", [](Driver& d) -> std::optional<std::string> {
                if (d.viewportMode() != "editor") {
                    return fmt::format("after a project opened the viewport is on the \"{}\" view, which follows the "
                                       "project's shot camera, not Inspect's own free camera",
                                       d.viewportMode());
                }
                return std::nullopt;
            })
            .step("note the viewport", [](Driver& d) {
                const auto p = d.viewportPose();
                for (int i = 0; i < 3; ++i) {
                    d.setNum("e" + std::to_string(i), p.eye[static_cast<std::size_t>(i)]);
                }
                return StepResult::done();
            })
            .frames("time passes", 90)
            .check("it did not orbit", [](Driver& d) -> std::optional<std::string> {
                const auto p = d.viewportPose();
                const std::array<float, 3> before{static_cast<float>(d.num("e0")), static_cast<float>(d.num("e1")),
                                                  static_cast<float>(d.num("e2"))};
                if (distance3(p.eye, before) > 0.01f) {
                    return fmt::format("the viewport camera moved {:.2f} m by itself in 90 frames (the project orbits "
                                       "its own camera; Inspect has its own)",
                                       distance3(p.eye, before));
                }
                return std::nullopt;
            })
            .step("point at the picture", [](Driver& d) {
                const auto c = d.canvasCentre();
                return d.moveTo(c[0], c[1]);
            })
            .step("fly forward", [](Driver& d) { return d.holdKey("Up", 12); })
            .step("note it", [](Driver& d) {
                const auto p = d.viewportPose();
                for (int i = 0; i < 3; ++i) {
                    d.setNum("e" + std::to_string(i), p.eye[static_cast<std::size_t>(i)]);
                }
                return StepResult::done();
            })
            .frames("time passes", 60)
            .check("where the person put it, it stays", [](Driver& d) -> std::optional<std::string> {
                const auto p = d.viewportPose();
                const std::array<float, 3> before{static_cast<float>(d.num("e0")), static_cast<float>(d.num("e1")),
                                                  static_cast<float>(d.num("e2"))};
                if (distance3(p.eye, before) > 0.01f) {
                    return fmt::format("after being moved the viewport drifted {:.2f} m on its own",
                                       distance3(p.eye, before));
                }
                return std::nullopt;
            })
            .cleanup("stop the transport", [](Driver& d) {
                d.setPlaying(false);
                (void)d.setProjectParam("camera/orbitSpeed", 0.0f);
                return StepResult::done();
            })
            .take());
    out.push_back(
        T("inspect.scroll-zooms-viewport", "inspect", "The scroll wheel over the viewport zooms; over the outline it does not")
            .screen("Inspect > Viewport, Outline")
            .component("viewport dolly")
            .expect("scrolling up over the viewport brings the camera nearer its target; scrolling down takes it away; "
                    "scrolling over the outline leaves the camera alone")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("free viewpoint", [](Driver& d) {
                d.setViewportMode("editor");
                return StepResult::done();
            })
            .frames("settle", 20)
            .step("note the distance", [](Driver& d) {
                const auto p = d.viewportPose();
                d.setNum("dist", distance3(p.eye, p.target));
                return StepResult::done();
            })
            .step("scroll up over the viewport", [](Driver& d) {
                const auto c = d.canvasCentre();
                return d.scroll(c[0], c[1], 3.0f);
            })
            .frames("settle", 6)
            .check("the camera came nearer", [](Driver& d) -> std::optional<std::string> {
                const auto p = d.viewportPose();
                const float now = distance3(p.eye, p.target);
                if (!(now < static_cast<float>(d.num("dist")) * 0.95f)) {
                    return fmt::format("scrolling up over the viewport left the distance at {:.2f} m (was {:.2f} m)", now,
                                       d.num("dist"));
                }
                return std::nullopt;
            })
            .step("scroll down over the viewport", [](Driver& d) {
                const auto c = d.canvasCentre();
                return d.scroll(c[0], c[1], -6.0f);
            })
            .frames("settle", 6)
            .check("and further away again", [](Driver& d) -> std::optional<std::string> {
                const auto p = d.viewportPose();
                if (!(distance3(p.eye, p.target) > static_cast<float>(d.num("dist")) * 1.05f)) {
                    return std::string("scrolling down over the viewport did not take the camera away");
                }
                return std::nullopt;
            })
            .step("note the pose", [](Driver& d) {
                const auto p = d.viewportPose();
                d.setNum("dist", distance3(p.eye, p.target));
                return StepResult::done();
            })
            .step("scroll over the outline", [](Driver& d) {
                for (const Item& it : d.items().items()) {
                    if (ui::e2e::windowMatches(it.window, it.rootWindow, kOutline) && it.reachable() && it.label.size() > 5 &&
                        it.label.compare(it.label.size() - 5, 5, "##row") == 0) {
                        return d.scroll((it.rect.x0 + it.rect.x1) * 0.5f, (it.rect.y0 + it.rect.y1) * 0.5f, 3.0f);
                    }
                }
                return StepResult::fail("no outline row to scroll over");
            })
            .frames("settle", 6)
            .check("the camera did not move", [](Driver& d) -> std::optional<std::string> {
                const auto p = d.viewportPose();
                if (std::abs(distance3(p.eye, p.target) - static_cast<float>(d.num("dist"))) > 0.001f) {
                    return std::string("scrolling over the outline zoomed the viewport");
                }
                return std::nullopt;
            })
            .take());
    out.push_back(
        T("inspect.clean-view", "inspect", "H (or the Clean view button) draws no helpers, and a click or drag in the picture selects nothing")
            .screen("Inspect > Viewport")
            .component("viewport overlay, picking")
            .expect("with an object selected, H removes its outline and name from the picture and keeps the selection in "
                    "the outline; a drag across the object then selects nothing; with Clean view off a click selects it")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("free viewpoint", [](Driver& d) {
                d.setViewportMode("editor");
                return StepResult::done();
            })
            .frames("settle", 20)
            .step("an object row", pickFramableRow)
            .step("click it", [](Driver& d) { return d.click(byId(kOutline, d.vars["row"])); })
            .frames("the camera arrives", 80)
            .step("point at the picture", [](Driver& d) {
                const auto c = d.canvasCentre();
                return d.moveTo(c[0] + 150.0f, c[1] + 150.0f);
            })
            .frames("settle", 10)
            .capture("clean-off")
            .frames("written", 6)
            .key("H", "H")
            .frames("settle", 10)
            .capture("clean-on")
            .frames("written", 6)
            .check("clean view is on", [](Driver& d) -> std::optional<std::string> {
                return d.cleanViewOn() ? std::nullopt : std::optional<std::string>("H did not turn the clean view on");
            })
            .check("the outline and name pixels are gone", [](Driver& d) -> std::optional<std::string> {
                const long changed = d.canvasPixelsChanged(d.outDir() / "captures" / "clean-off.png",
                                                           d.outDir() / "captures" / "clean-on.png");
                if (changed < 40) {
                    return fmt::format("clean view changed only {} pixels in the picture: the selection outline and the "
                                       "name are still drawn", changed);
                }
                return std::nullopt;
            })
            .check("the selection itself is untouched", [](Driver& d) -> std::optional<std::string> {
                return d.store().workspace.project.selection.empty()
                           ? std::optional<std::string>("clean view cleared the selection")
                           : std::nullopt;
            })
            .step("clear the selection", [](Driver& d) {
                d.store().clearSelection();
                return StepResult::done();
            })
            .step("drag across the object", [](Driver& d) {
                const auto at = d.screenPointOf(nodeOfRow(d.vars["row"]));
                if (!at) {
                    return StepResult::fail("the object is not in the picture");
                }
                return d.drag((*at)[0] - 25.0f, (*at)[1], (*at)[0] + 25.0f, (*at)[1], 8);
            })
            .step("click the object", [](Driver& d) {
                const auto at = d.screenPointOf(nodeOfRow(d.vars["row"]));
                if (!at) {
                    return StepResult::fail("the object is not in the picture");
                }
                return d.clickAt((*at)[0], (*at)[1]);
            })
            .frames("the pick would land", 30)
            .check("nothing was selected", [](Driver& d) -> std::optional<std::string> {
                if (!d.store().workspace.project.selection.empty()) {
                    return std::string("with the clean view on, a drag or click in the picture selected something");
                }
                return std::nullopt;
            })
            .key("H again", "H")
            .frames("settle", 6)
            .step("click the object", [](Driver& d) {
                const auto at = d.screenPointOf(nodeOfRow(d.vars["row"]));
                if (!at) {
                    return StepResult::fail("the object is not in the picture");
                }
                return d.clickAt((*at)[0], (*at)[1]);
            })
            .frames("the pick", 30)
            .check("with the clean view off a click selects", [](Driver& d) -> std::optional<std::string> {
                if (d.cleanViewOn()) {
                    return std::string("H did not turn the clean view off");
                }
                if (d.store().workspace.project.selection.empty()) {
                    return std::string("a click on the object selected nothing");
                }
                return std::nullopt;
            })
            .cleanup("clean view off", [](Driver& d) {
                d.setCleanView(false);
                return StepResult::done();
            })
            .take());
    out.push_back(
        withSceneNote(T("inspect.scene-note-anchors", "inspect", "A note made on an object marks a place in the scene and stays on it as the camera moves")
            .screen("Inspect > Viewport")
            .component("notes, viewport")
            .expect("a note made on an object with the Note tool is anchored to a world point on that object, it shows in "
                    "the picture there, and when the camera moves its pin moves with the place")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("free viewpoint", [](Driver& d) {
                d.setViewportMode("editor");
                return StepResult::done();
            })
            .frames("settle", 20))
            .check("the anchor lies on the object it names", [](Driver& d) -> std::optional<std::string> {
                const Driver::SceneNote n = d.newestSceneNote();
                if (n.node.empty()) {
                    return std::string("the note snapped to no object though it was made on one");
                }
                const Driver::Sphere sp = d.nodeSphere(n.node);
                const std::array<float, 3> w{static_cast<float>(n.world[0]), static_cast<float>(n.world[1]),
                                             static_cast<float>(n.world[2])};
                if (!sp.ok || distance3(w, sp.centre) > sp.radius * 1.2f + 0.05f) {
                    return fmt::format("the anchor is not on \"{}\" ({:.2f} m from its centre, radius {:.2f})", n.node,
                                       sp.ok ? distance3(w, sp.centre) : -1.0f, sp.radius);
                }
                return std::nullopt;
            })
            .check("its pin is in the picture", [](Driver& d) -> std::optional<std::string> {
                const auto at = d.screenPointOfWorld(d.newestSceneNote().world);
                if (!at || d.noteMarksDrawn() < 1) {
                    return std::string("the note's pin is not drawn over the picture");
                }
                d.setNum("px", (*at)[0]);
                d.setNum("py", (*at)[1]);
                return std::nullopt;
            })
            .step("fly sideways", [](Driver& d) { return d.holdKey("Right", 10); })
            .frames("settle", 6)
            .check("the pin moved with the scene", [](Driver& d) -> std::optional<std::string> {
                const auto at = d.screenPointOfWorld(d.newestSceneNote().world);
                if (!at) {
                    return std::string("after the camera moved the note's place is out of the picture");
                }
                const float moved = std::abs((*at)[0] - static_cast<float>(d.num("px"))) +
                                    std::abs((*at)[1] - static_cast<float>(d.num("py")));
                if (moved < 3.0f) {
                    return std::string("the camera moved but the note's pin stayed where it was on the screen");
                }
                return std::nullopt;
            })
            .cleanup("notes cleared", [](Driver& d) {
                d.clearNotes();
                return StepResult::done();
            })
            .take());

    out.push_back(
        withSceneNote(T("inspect.scene-note-click-frames", "inspect", "Clicking a note's pin brings its place into view")
            .screen("Inspect > Viewport")
            .component("notes, viewport camera")
            .expect("with the camera moved away, a click on the note's pin selects the note and the camera glides to frame "
                    "the object it is on")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("free viewpoint", [](Driver& d) {
                d.setViewportMode("editor");
                return StepResult::done();
            })
            .frames("settle", 20))
            .step("fly aside", [](Driver& d) { return d.holdKey("Right", 14); })
            .frames("settle", 6)
            .step("click the pin", [](Driver& d) {
                const auto at = d.screenPointOfWorld(d.newestSceneNote().world);
                if (!at) {
                    return StepResult::fail("the note's pin is not in the picture to click");
                }
                // The disc sits above the point it marks.
                return d.clickAt((*at)[0], (*at)[1] - 17.0f);
            })
            .frames("the glide", 80)
            .check("the note is selected", [](Driver& d) -> std::optional<std::string> {
                if (d.create() == nullptr || d.create()->notes().selected() != d.vars["noteId"]) {
                    return std::string("a click on the pin did not select the note");
                }
                return std::nullopt;
            })
            .check("the camera framed its object", [](Driver& d) { return framedOn(d, d.newestSceneNote().node); })
            .cleanup("notes cleared", [](Driver& d) {
                d.clearNotes();
                return StepResult::done();
            })
            .take());

    out.push_back(
        withSceneNote(T("inspect.scene-note-stays-when-flying-back", "inspect", "A note's pin stays in the picture when the camera backs away")
            .screen("Inspect > Viewport")
            .component("notes, viewport")
            .expect("a note on the object the camera is framed on is still in the picture, drawn, after the camera flies "
                    "back from it")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("free viewpoint", [](Driver& d) {
                d.setViewportMode("editor");
                return StepResult::done();
            })
            .frames("settle", 20))
            .step("fly back (Down)", [](Driver& d) { return d.holdKey("Down", 6); })
            .frames("settle", 6)
            .check("the pin is still in the picture", [](Driver& d) -> std::optional<std::string> {
                const Driver::SceneNote n = d.newestSceneNote();
                const auto at = d.screenPointOfWorld(n.world);
                const Driver::Pose p = d.viewportPose();
                if (!at || d.noteMarksDrawn() < 1) {
                    return fmt::format(
                        "after flying back the pin is not drawn (marks {}, projected {}): eye ({:.2f}, {:.2f}, {:.2f}), "
                        "target ({:.2f}, {:.2f}, {:.2f}), world ({:.2f}, {:.2f}, {:.2f})",
                        d.noteMarksDrawn(), at ? "yes" : "no", p.eye[0], p.eye[1], p.eye[2], p.target[0], p.target[1],
                        p.target[2], n.world[0], n.world[1], n.world[2]);
                }
                return std::nullopt;
            })
            .cleanup("notes cleared", [](Driver& d) {
                d.clearNotes();
                return StepResult::done();
            })
            .take());

    out.push_back(
        withSceneNote(T("inspect.scene-note-clean-view", "inspect", "The clean view hides note pins")
            .screen("Inspect > Viewport")
            .component("notes, clean view")
            .expect("with a note in view, H takes its pin off the picture, and H again brings it back")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("free viewpoint", [](Driver& d) {
                d.setViewportMode("editor");
                return StepResult::done();
            })
            .frames("settle", 20))
            .check("the pin is drawn", [](Driver& d) -> std::optional<std::string> {
                return d.noteMarksDrawn() >= 1 ? std::nullopt : std::optional<std::string>("the note's pin is not drawn");
            })
            .key("H", "H")
            .frames("settle", 6)
            .check("no pin in clean view", [](Driver& d) -> std::optional<std::string> {
                if (!d.cleanViewOn()) {
                    return std::string("H did not turn the clean view on");
                }
                if (d.noteMarksDrawn() != 0) {
                    return fmt::format("clean view still draws {} note mark(s)", d.noteMarksDrawn());
                }
                return std::nullopt;
            })
            .key("H again", "H")
            .frames("settle", 6)
            .check("the pin is back", [](Driver& d) -> std::optional<std::string> {
                return d.noteMarksDrawn() >= 1 ? std::nullopt : std::optional<std::string>("the pin did not come back");
            })
            .cleanup("clean view off", [](Driver& d) {
                d.setCleanView(false);
                d.clearNotes();
                return StepResult::done();
            })
            .take());

    // ---- the owner's saved state (ADR-2870, ADR-2871) -------------------------------------------------------------
    // The cases above start from default preferences. The owner's settings keep the canvas's preview mode on Output
    // Frame and the clean view on; with those, the fly keys, the viewpoint menu and the Note tool did nothing.
    const auto ownerState = [](Driver& d) {
        d.setPreviewMode("outputFrame");
        d.setCleanView(true);
        return StepResult::done();
    };
    const auto defaultState = [](Driver& d) {
        d.setPreviewMode("workspace");
        d.setCleanView(false);
        d.setViewportMode("editor");
        return StepResult::done();
    };
    const auto pointAtPicture = [](Driver& d) {
        const auto c = d.canvasCentre();
        return d.moveTo(c[0], c[1]);
    };
    const auto notePose = [](Driver& d) {
        const auto p = d.viewportPose();
        for (int i = 0; i < 3; ++i) {
            d.setNum("e" + std::to_string(i), p.eye[static_cast<std::size_t>(i)]);
        }
        return StepResult::done();
    };
    const auto poseMoved = [](Driver& d) -> std::optional<std::string> {
        const auto p = d.viewportPose();
        const std::array<float, 3> before{static_cast<float>(d.num("e0")), static_cast<float>(d.num("e1")),
                                          static_cast<float>(d.num("e2"))};
        if (distance3(p.eye, before) < 0.05f) {
            return fmt::format("holding an arrow key over the viewport did not move the camera (the viewport shows the "
                               "\"{}\" view)",
                               d.viewportMode());
        }
        return std::nullopt;
    };

    out.push_back(
        T("inspect.owner-prefs-fly-keys", "inspect", "With an Output Frame preview mode and the clean view saved, the arrows still fly")
            .screen("Inspect > Viewport")
            .component("keyboard fly-through, preferences")
            .expect("with the preferences the owner keeps (canvas preview mode Output Frame, clean view on), Inspect shows "
                    "its free viewpoint and holding Up over the viewport moves it")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("the owner's preferences", ownerState)
            .step("free viewpoint", [](Driver& d) {
                d.setViewportMode("editor");
                return StepResult::done();
            })
            .frames("settle", 20)
            .check("the viewport shows the free viewpoint", [](Driver& d) -> std::optional<std::string> {
                if (d.viewportMode() != "editor") {
                    return fmt::format("the editor viewpoint is chosen but the viewport shows the \"{}\" view",
                                       d.viewportMode());
                }
                return std::nullopt;
            })
            .step("point at the picture", pointAtPicture)
            .step("note the camera", notePose)
            .step("hold Up", [](Driver& d) { return d.holdKey("Up", 15); })
            .frames("settle", 4)
            .check("the camera moved", poseMoved)
            .cleanup("default preferences", defaultState)
            .take());

    out.push_back(
        T("inspect.owner-prefs-leave-film", "inspect", "The viewpoint menu leaves the film's camera for the free viewpoint, and goes back")
            .screen("Inspect > Viewport toolbar")
            .component("viewpoint menu, preferences")
            .expect("with the owner's preferences and the viewport on the film's camera, choosing Editor viewpoint from the "
                    "toolbar's menu shows the free viewpoint, which the arrows move; choosing Film camera shows the film "
                    "again, where it was")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("the owner's preferences", ownerState)
            .step("on the film's camera", [](Driver& d) {
                d.setViewportMode("film");
                return StepResult::done();
            })
            .frames("settle", 20)
            .step("note the film's camera", [](Driver& d) {
                const auto p = d.viewportPose();
                for (int i = 0; i < 3; ++i) {
                    d.setNum("f" + std::to_string(i), p.eye[static_cast<std::size_t>(i)]);
                }
                return StepResult::done();
            })
            .click("open the viewpoint menu", in(kCanvas, "Film"))
            .frames("open", 4)
            .click("Editor viewpoint", in("##Popup_", "Editor viewpoint"))
            .frames("settle", 10)
            .check("the viewport left the film's camera", [](Driver& d) -> std::optional<std::string> {
                if (d.viewportMode() != "editor") {
                    return fmt::format("after choosing Editor viewpoint the viewport still shows the \"{}\" view",
                                       d.viewportMode());
                }
                return std::nullopt;
            })
            .step("point at the picture", pointAtPicture)
            .step("note the camera", notePose)
            .step("hold Right", [](Driver& d) { return d.holdKey("Right", 15); })
            .frames("settle", 4)
            .check("the arrows move the free viewpoint", poseMoved)
            .click("open the viewpoint menu again", in(kCanvas, "Editor viewpoint"))
            .frames("open", 4)
            .click("Film camera", in("##Popup_", "Film camera"))
            .frames("settle", 10)
            .check("back on the film's camera, where it was", [](Driver& d) -> std::optional<std::string> {
                if (d.viewportMode() != "film") {
                    return fmt::format("after choosing Film camera the viewport shows the \"{}\" view", d.viewportMode());
                }
                const auto p = d.viewportPose();
                const std::array<float, 3> film{static_cast<float>(d.num("f0")), static_cast<float>(d.num("f1")),
                                                static_cast<float>(d.num("f2"))};
                if (distance3(p.eye, film) > 0.01f) {
                    return fmt::format("the film's camera moved {:.2f} m while the free viewpoint was flown",
                                       distance3(p.eye, film));
                }
                return std::nullopt;
            })
            .cleanup("default preferences", defaultState)
            .take());

    out.push_back(
        withSceneNote(T("inspect.note-in-clean-view", "inspect", "A note is taken with the clean view on")
                          .screen("Inspect > Viewport")
                          .component("notes, clean view")
                          .expect("with the clean view on, the Note tool still takes a note: N, a click on an object, "
                                  "typing and Enter add a note anchored in the scene, and the clean view stays on")
                          .tag("real-input")
                          .step("project", needProject, 20.0)
                          .step("go to Inspect", goInspect)
                          .step("free viewpoint", [](Driver& d) {
                              d.setViewportMode("editor");
                              return StepResult::done();
                          })
                          .frames("settle", 20),
                      /*cleanView=*/true)
            .check("the clean view is still on", [](Driver& d) -> std::optional<std::string> {
                return d.cleanViewOn() ? std::nullopt
                                       : std::optional<std::string>("taking the note turned the clean view off");
            })
            .cleanup("notes cleared, clean view off", [](Driver& d) {
                d.clearNotes();
                return StepResult::done();
            })
            .take());
}

} // namespace avgen::app::e2e
