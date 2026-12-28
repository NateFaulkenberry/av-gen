// Studio E2E: the Inspect workspace as a whole (ADR-2750..): the tab groups, framing, flying, docking and 3D notes.
// Each test uses real input through the application's own input path and checks what happened in Studio, not pixels.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "app/engine.hpp"
#include "audio/audio_file.hpp"
#include "scene/composition.hpp"
#include "ui/studio/store.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <imgui_internal.h>

namespace avgen::app::e2e {

namespace {

constexpr const char* kAssetsPanel = "###inspect.assets";
constexpr const char* kStemsPanel = "###inspect.stems";
constexpr const char* kOutline = "###inspect.outline";
constexpr const char* kCanvas = "###inspect.canvas";
constexpr const char* kInspectTransport = "###inspect.transport";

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

// The outline's object row with the largest bounds (below a world-sized one): a big object is one a click in the picture
// reliably lands on. The row in vars["row"].
StepResult pickLargeRow(Driver& d) {
    std::string best;
    float bestRadius = 0.0f;
    std::map<std::string, int> seen;
    for (const Item& it : d.items().items()) {
        if (ui::e2e::windowMatches(it.window, it.rootWindow, kOutline) && it.reachable() && it.label.size() > 5 &&
            it.label.compare(it.label.size() - 5, 5, "##row") == 0 && seen[it.label]++ == 0) {
            const Driver::Sphere s = d.nodeSphere(nodeOfRow(it.label));
            if (s.ok && s.radius < 500.0f && s.radius > bestRadius) {
                bestRadius = s.radius;
                best = it.label;
            }
        }
    }
    if (best.empty()) {
        return StepResult::fail("the outline shows no object row with bounds");
    }
    d.vars["row"] = best;
    return StepResult::done();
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
    // A node must hold still to be a fair subject: a note is anchored to a world point at the time of the click, and a
    // check against the node's bounds later is a check against wherever a moving node (Neon Dreams' aliens, craft and
    // fireworks) has gone since. Static is a property of the node: its bounds do not change over a second of frames.
    // The first call writes down where each candidate is, and the step runs on until the frames have passed.
    constexpr int kStillFrames = 40;
    const bool sampling = d.vars.count("pickStill") != 0;
    auto sphereKey = [](const std::string& node) { return "pickAt:" + node; };
    auto sphereText = [](const Driver::Sphere& s) {
        return fmt::format("{:.4f},{:.4f},{:.4f},{:.4f}", s.centre[0], s.centre[1], s.centre[2], s.radius);
    };
    if (!sampling) {
        for (const std::string& l : order) {
            if (seen[l] == 1) {
                const std::string node = nodeOfRow(l);
                if (const Driver::Sphere s = d.nodeSphere(node); s.ok) {
                    d.vars[sphereKey(node)] = sphereText(s);
                }
            }
        }
        d.vars["pickStill"] = "0";
        return StepResult::running("watching which objects hold still");
    }
    const int waited = std::stoi(d.vars["pickStill"]) + 1;
    d.vars["pickStill"] = std::to_string(waited);
    if (waited < kStillFrames) {
        return StepResult::running("watching which objects hold still");
    }
    // A node that holds still: it has not moved by more than a tenth of its radius over those frames (a floating isle
    // that bobs a few centimetres is a fair subject, a flier crossing the district is not).
    const auto holdsStill = [&](const std::string& node, const Driver::Sphere& s) {
        const auto at = d.vars.find(sphereKey(node));
        float x = 0, y = 0, z = 0, r = 0;
        if (at == d.vars.end() || std::sscanf(at->second.c_str(), "%f,%f,%f,%f", &x, &y, &z, &r) != 4) {
            return false;
        }
        return distance3({x, y, z}, s.centre) <= 0.1f * s.radius && std::abs(r - s.radius) <= 0.1f * s.radius;
    };
    // And compact: the bounds of a scattered distribution (Neon Dreams' "kiosk" spans the district) put its centre in
    // empty air, where a click finds nothing. Of the objects that hold still, the smaller half by radius is used.
    std::vector<float> radii;
    for (const std::string& l : order) {
        if (seen[l] == 1) {
            const std::string node = nodeOfRow(l);
            const Driver::Sphere s = d.nodeSphere(node);
            if (s.ok && s.radius >= 0.05f && holdsStill(node, s)) {
                radii.push_back(s.radius);
            }
        }
    }
    std::sort(radii.begin(), radii.end());
    const float compactRadius = radii.empty() ? 0.0f : radii[(radii.size() - 1) / 2];
    std::string best;
    float bestFar = -1.0f;
    int moving = 0;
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
        if (!holdsStill(node, s)) {
            ++moving;
            continue;
        }
        if (s.radius > compactRadius) {
            continue;
        }
        // Prefer the one the camera is looking furthest from: framing it has to move the camera a lot.
        const float far = distance3(pose.target, s.centre);
        if (far > bestFar) {
            bestFar = far;
            best = l;
        }
    }
    for (auto it = d.vars.begin(); it != d.vars.end();) {
        it = (it->first.rfind("pickAt:", 0) == 0 || it->first == "pickStill") ? d.vars.erase(it) : std::next(it);
    }
    if (best.empty()) {
        return StepResult::fail(fmt::format("the outline shows no object row with bounds that hold still ({} rows seen, "
                                            "{} moving)", order.size(), moving));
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

// Steps that leave one scene note made with Space + click on an object the camera was framed on: the object's row in
// vars["row"], the note's id in vars["noteId"].
T& withSceneNote(T& t, bool cleanView = false) {
    t.step("no notes from an earlier case", [cleanView](Driver& d) {
            d.clearNotes();
            d.setCleanView(cleanView); // the owner keeps the clean view on: a note is taken with it on
            return StepResult::done();
        })
        .step("an object row", pickFramableRow, 30.0)
        .step("click it", [](Driver& d) { return d.click(byId(kOutline, d.vars["row"])); })
        .frames("the camera arrives", 60)
        .step("point at the picture", [](Driver& d) {
            const auto c = d.canvasCentre();
            return d.moveTo(c[0], c[1]);
        })
        .step("Space + click the object", [](Driver& d) {
            const auto at = d.screenPointOf(nodeOfRow(d.vars["row"]));
            if (!at) {
                return StepResult::fail("the object is not in the picture to put a note on");
            }
            return d.dragHeld("Space", (*at)[0], (*at)[1], (*at)[0], (*at)[1], 0);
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
        T("inspect.main-track", "inspect", "The Stems tab removes the main track, and undo puts it back")
            .screen("Inspect > Stems")
            .component("Remove main track")
            .expect("with a main track in the project the button removes it as one undo step, and undo restores it")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("a main track",
                  [](Driver& d) {
                      const std::filesystem::path wav = d.projectFile().parent_path() / "audio" / "e2e-main-track.wav";
                      std::error_code ec;
                      std::filesystem::create_directories(wav.parent_path(), ec);
                      std::vector<float> mono(48000, 0.0f);
                      for (std::size_t i = 0; i < mono.size(); i += 24000) {
                          mono[i] = 0.5f;
                      }
                      if (!audio::AudioFile::fromInterleaved(std::move(mono), 1, 48000).writeWav(wav)) {
                          return StepResult::fail("the song could not be written");
                      }
                      return d.engine()->loadAudio(wav) ? StepResult::done() : StepResult::fail("the song did not load");
                  })
            .step("the Stems tab", [](Driver& d) { return clickDockTab(d, "Stems", kStemsPanel); })
            .click("Remove main track", exactly(kStemsPanel, "Remove main track"))
            .frames("settle", 10)
            .check("the song is gone",
                   [](Driver& d) -> std::optional<std::string> {
                       return d.engine()->audioClips().empty() ? std::nullopt : std::optional<std::string>("still there");
                   })
            .step("undo", [](Driver& d) { return d.key("Cmd+Z"); })
            .frames("settle after undo", 10)
            .check("the song is back",
                   [](Driver& d) -> std::optional<std::string> {
                       return d.engine()->audioClips().size() == 1 ? std::nullopt
                                                                   : std::optional<std::string>("undo did not restore it");
                   })
            .check("no error logged", noErrorsLogged)
            .cleanup("no main track",
                     [](Driver& d) {
                         (void)d.engine()->setAudioClips({});
                         return StepResult::done();
                     })
            .take());

    out.push_back(
        T("inspect.contact-sounds", "inspect", "The Stems tab turns contact sounds off and down, and says while they are being made")
            .screen("Inspect > Stems")
            .component("Play contact sounds, Level")
            .expect("both rest disabled until a rule plays a sound and stay where they are; then the sounds are made, which "
                    "the tab says; the checkbox and the level reach the scene, one undo step each")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("the Stems tab", [](Driver& d) { return clickDockTab(d, "Stems", kStemsPanel); })
            .waitFor("the controls", [](Driver& d) { return d.present(in(kStemsPanel, "Play contact sounds")); }, "the checkbox", 5.0)
            .check("both are disabled", [](Driver& d) -> std::optional<std::string> {
                const Item* on = d.find(in(kStemsPanel, "Play contact sounds"));
                const Item* level = d.find(byId(kStemsPanel, "##contactSounds.level"));
                if (on == nullptr || level == nullptr || !on->disabled || !level->disabled) {
                    return std::string("with no rule that plays a sound, the checkbox and the level should be there and disabled");
                }
                d.setNum("soundsY", on->rect.y0);
                return std::nullopt;
            })
            .step("a rule that plays one", [](Driver& d) {
                std::string err;
                (void)d.callTool("contact.set_rule", {{"name", "e2e steps"}, {"when", {{"kind", "foot"}}},
                                                      {"do", nlohmann::json::array({{{"sound", {{"play", "step"}}}}})}}, &err);
                d.setNum("depth", static_cast<double>(d.undoDepth()));
                return err.empty() ? StepResult::done() : StepResult::fail(err);
            })
            .waitFor("it says they are being made", [](Driver& d) { return d.contactSounds() == ContactSoundPreview::State::Making; },
                     "the sounds to be on their way", 5.0)
            .capture("inspect-contact-sounds-making")
            .waitFor("made", [](Driver& d) { return d.contactSounds() == ContactSoundPreview::State::Ready; }, "the sounds", 60.0)
            .check("the controls stayed where they were", [](Driver& d) -> std::optional<std::string> {
                const Item* on = d.find(in(kStemsPanel, "Play contact sounds"));
                if (on == nullptr || on->disabled || on->rect.y0 != static_cast<float>(d.num("soundsY"))) {
                    return std::string("the checkbox is not live in the place it had");
                }
                return std::nullopt;
            })
            .step("drag the level down", [](Driver& d) {
                if (d.phase() == 0) {
                    const Item* s = d.find(byId(kStemsPanel, "##contactSounds.level"));
                    if (s == nullptr) {
                        return StepResult::fail("there is no level");
                    }
                    d.setNum("lx", 0.5f * (s->rect.x0 + s->rect.x1));
                    d.setNum("ly", 0.5f * (s->rect.y0 + s->rect.y1));
                }
                return d.drag(static_cast<float>(d.num("lx")), static_cast<float>(d.num("ly")), static_cast<float>(d.num("lx")) - 40.0f,
                              static_cast<float>(d.num("ly")));
            })
            .waitFor("the scene has it", [](Driver& d) { return d.engine()->composition()->contactRules().sound.level < -2.0f; }, "a lower level", 5.0)
            .step("and still the same track after it has settled", [](Driver& d) {
                if (d.contactSounds() != ContactSoundPreview::State::Ready) {
                    return StepResult::running("not ready");
                }
                return d.wait(90);
            }, 60.0)
            .click("turn them off", in(kStemsPanel, "Play contact sounds"))
            .waitFor("off", [](Driver& d) {
                return !d.engine()->composition()->contactRules().sound.on &&
                       d.contactSounds() == ContactSoundPreview::State::Off;
            }, "the scene to have them off", 5.0)
            .check("one undo step each", [](Driver& d) -> std::optional<std::string> {
                if (d.undoDepth() != static_cast<std::size_t>(d.num("depth")) + 2) {
                    return fmt::format("{} undo steps for two edits", static_cast<double>(d.undoDepth()) - d.num("depth"));
                }
                return std::nullopt;
            })
            .key("undo", "Cmd+Z")
            .waitFor("on again", [](Driver& d) { return d.engine()->composition()->contactRules().sound.on; }, "the scene to have them on", 5.0)
            .check("no error logged", noErrorsLogged)
            .cleanup("take the rule away", [](Driver& d) {
                std::string err;
                (void)d.callTool("contact.set_rule", {{"name", "e2e steps"}, {"remove", true}}, &err);
                (void)d.callTool("contact.set_sound", {{"on", true}, {"level", 0}}, &err);
                return StepResult::done();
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
            .step("an object row", pickFramableRow, 30.0)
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
            .step("an object row", pickFramableRow, 30.0)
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
            .step("back away with S", [](Driver& d) { return d.holdKey("S", 8); })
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
        T("inspect.fly-keys", "inspect", "W moves the camera forward; keys in a text field do not")
            .screen("Inspect > Viewport, Outline search")
            .component("keyboard fly-through")
            .expect("holding W with the pointer on the viewport moves the camera along its view; the same key pressed into "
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
            .step("hold W", [](Driver& d) { return d.holdKey("W", 15); })
            .frames("settle", 4)
            .check("the camera moved",
                   [](Driver& d) -> std::optional<std::string> {
                       const auto p = d.viewportPose();
                       const std::array<float, 3> before{static_cast<float>(d.num("ex")), static_cast<float>(d.num("ey")),
                                                         static_cast<float>(d.num("ez"))};
                       if (distance3(p.eye, before) < 0.05f) {
                           return std::string("holding W over the viewport did not move the camera");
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
            .step("hold W in the field", [](Driver& d) { return d.holdKey("W", 10); })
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

    // ADR-3040: WASD fly the camera and never choose a tool; 1 2 3 4 are the tools; the arrows nudge the selection.
    out.push_back(
        T("inspect.wasd-flies-and-keeps-the-tool", "inspect", "W flies the camera and does not change the tool")
            .screen("Inspect > Viewport")
            .component("keyboard fly-through, tool keys")
            .expect("with the Rotate tool on, holding W over the viewport moves the camera and the tool is still Rotate")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("free viewpoint, Rotate tool", [](Driver& d) {
                d.setViewportMode("editor");
                d.setEditorTool("rotate");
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
            .step("hold W", [](Driver& d) { return d.holdKey("W", 15); })
            .frames("settle", 4)
            .check("the camera moved",
                   [](Driver& d) -> std::optional<std::string> {
                       const auto p = d.viewportPose();
                       const std::array<float, 3> before{static_cast<float>(d.num("ex")), static_cast<float>(d.num("ey")),
                                                         static_cast<float>(d.num("ez"))};
                       if (distance3(p.eye, before) < 0.05f) {
                           return std::string("holding W over the viewport did not move the camera");
                       }
                       return std::nullopt;
                   })
            .check("the tool is unchanged", [](Driver& d) -> std::optional<std::string> {
                if (d.editorTool() != "rotate") {
                    return fmt::format("W changed the tool to \"{}\"; it only flies", d.editorTool());
                }
                return std::nullopt;
            })
            .take());

    out.push_back(
        T("inspect.digit-selects-tool", "inspect", "2 chooses the Move tool, 3 Rotate, 4 Scale, 1 Select")
            .screen("Inspect > Viewport")
            .component("tool keys")
            .expect("with the pointer on the viewport, pressing 2 makes Move the tool, then 3 Rotate and 4 Scale")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("free viewpoint, Scale tool", [](Driver& d) {
                d.setViewportMode("editor");
                d.setEditorTool("scale");
                return StepResult::done();
            })
            .frames("settle", 20)
            .step("point at the picture", [](Driver& d) {
                const auto c = d.canvasCentre();
                return d.moveTo(c[0], c[1]);
            })
            .key("press 2", "2")
            .frames("settle", 2)
            .check("2 chose Move", [](Driver& d) -> std::optional<std::string> {
                return d.editorTool() == "move" ? std::nullopt
                                                : std::optional<std::string>(fmt::format("after 2 the tool is \"{}\"", d.editorTool()));
            })
            .key("press 3", "3")
            .frames("settle", 2)
            .check("3 chose Rotate", [](Driver& d) -> std::optional<std::string> {
                return d.editorTool() == "rotate" ? std::nullopt
                                                  : std::optional<std::string>(fmt::format("after 3 the tool is \"{}\"", d.editorTool()));
            })
            .key("press 4", "4")
            .frames("settle", 2)
            .check("4 chose Scale", [](Driver& d) -> std::optional<std::string> {
                return d.editorTool() == "scale" ? std::nullopt
                                                 : std::optional<std::string>(fmt::format("after 4 the tool is \"{}\"", d.editorTool()));
            })
            .take());

    out.push_back(
        T("inspect.arrow-nudges-selection", "inspect", "An arrow key nudges the selected object")
            .screen("Inspect > Viewport")
            .component("selection nudge")
            .expect("with an object selected and the pointer on the viewport, Right moves it along +X by the nudge step, "
                    "and the camera stays where it is")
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
            .frames("the camera glides there", 80)
            .step("point at the picture", [](Driver& d) {
                const auto c = d.canvasCentre();
                return d.moveTo(c[0], c[1] + 1.0f);
            })
            .step("note the object and the camera", [](Driver& d) {
                const Driver::Sphere sph = d.nodeSphere(nodeOfRow(d.vars["row"]));
                if (!sph.ok) {
                    return StepResult::fail("the selected object has no bounds");
                }
                d.setNum("ox", sph.centre[0]);
                const auto p = d.viewportPose();
                d.setNum("ex", p.eye[0]);
                d.setNum("ey", p.eye[1]);
                d.setNum("ez", p.eye[2]);
                return StepResult::done();
            })
            .key("press Right", "Right")
            .frames("settle", 4)
            .check("the object moved along +X", [](Driver& d) -> std::optional<std::string> {
                const Driver::Sphere sph = d.nodeSphere(nodeOfRow(d.vars["row"]));
                const double moved = sph.centre[0] - d.num("ox");
                if (moved < 0.01) {
                    return fmt::format("Right moved the selected object by {:.3f} m along +X; it should nudge it", moved);
                }
                return std::nullopt;
            })
            .check("the camera stayed", [](Driver& d) -> std::optional<std::string> {
                const auto p = d.viewportPose();
                const std::array<float, 3> before{static_cast<float>(d.num("ex")), static_cast<float>(d.num("ey")),
                                                  static_cast<float>(d.num("ez"))};
                if (distance3(p.eye, before) > 0.01f) {
                    return std::string("an arrow key flew the camera");
                }
                return std::nullopt;
            })
            .take());

    out.push_back(
        T("inspect.keys-in-a-text-field", "inspect", "W and 2 typed into a text field neither fly nor choose a tool")
            .screen("Inspect > Outline search")
            .component("keyboard fly-through, tool keys")
            .expect("with the pointer over the viewport and the outline search focused, real W and 2 key presses leave the "
                    "camera and the tool alone")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("free viewpoint, Rotate tool", [](Driver& d) {
                d.setViewportMode("editor");
                d.setEditorTool("rotate");
                return StepResult::done();
            })
            .frames("settle", 20)
            .type("focus the outline search", byId(kOutline, "##outline-search"), "")
            .step("move the pointer over the picture (the field keeps the keyboard)", [](Driver& d) {
                const auto c = d.canvasCentre();
                return d.moveTo(c[0], c[1]);
            })
            .check("the field still has the keyboard", [](Driver& d) -> std::optional<std::string> {
                return ImGui::GetIO().WantTextInput ? std::nullopt
                                                    : std::optional<std::string>("the search field lost the keyboard");
            })
            .step("note the camera", [](Driver& d) {
                const auto p = d.viewportPose();
                d.setNum("ex", p.eye[0]);
                d.setNum("ey", p.eye[1]);
                d.setNum("ez", p.eye[2]);
                return StepResult::done();
            })
            .step("hold W in the field", [](Driver& d) { return d.holdKey("W", 12); })
            .key("press 2 in the field", "2")
            .frames("settle", 4)
            .check("the camera stayed", [](Driver& d) -> std::optional<std::string> {
                const auto p = d.viewportPose();
                const std::array<float, 3> before{static_cast<float>(d.num("ex")), static_cast<float>(d.num("ey")),
                                                  static_cast<float>(d.num("ez"))};
                if (distance3(p.eye, before) > 0.01f) {
                    return fmt::format("W typed into the search field flew the camera by {:.2f} m", distance3(p.eye, before));
                }
                return std::nullopt;
            })
            .check("the tool stayed", [](Driver& d) -> std::optional<std::string> {
                return d.editorTool() == "rotate"
                           ? std::nullopt
                           : std::optional<std::string>(fmt::format("2 typed into the search field made the tool \"{}\"", d.editorTool()));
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
                      // The viewport's own node takes no panel over it, so its middle is not a drop; the left arrow of the
                      // drop guide, a little left of that middle, is: the panel splits in beside the viewport.
                      ImGuiWindow* canvasWin = nullptr;
                      std::string canvasWhy;
                      const ImGuiDockNode* canvasNode = panelDockNode(kCanvas, &canvasWin, &canvasWhy);
                      if (canvasNode == nullptr) {
                          return StepResult::fail("the Viewport is not docked: " + canvasWhy);
                      }
                      const float tx = canvasNode->Pos.x + canvasNode->Size.x * 0.5f - ImGui::GetFontSize() * 3.0f;
                      const float ty = canvasNode->Pos.y + canvasNode->Size.y * 0.5f;
                      return d.drag(static_cast<float>(d.num("_tx")), static_cast<float>(d.num("_ty")), tx, ty, 14);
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
            .step("hold D", [](Driver& d) { return d.holdKey("D", 25); })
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
            .step("fly away from the camera (S)", [](Driver& d) { return d.holdKey("S", 20); })
            .step("fly away higher", [](Driver& d) { return d.holdKey("E", 20); })
            .frames("render", 8)
            .step("the picture before", [](Driver& d) {
                d.vars["hash0"] = std::to_string(d.pictureStats().hash);
                return StepResult::done();
            })
            .step("click Look through", [](Driver& d) { return d.click(in("###inspect.inspector", "Look through")); })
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
            .step("fly forward", [](Driver& d) { return d.holdKey("W", 12); })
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
            .step("an object row", pickFramableRow, 30.0)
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
                const auto at = d.pickablePointOf(nodeOfRow(d.vars["row"]));
                if (!at) {
                    return StepResult::fail("no point in the picture where a click picks the object");
                }
                return d.drag((*at)[0] - 25.0f, (*at)[1], (*at)[0] + 25.0f, (*at)[1], 8);
            })
            .step("click the object", [](Driver& d) {
                const auto at = d.pickablePointOf(nodeOfRow(d.vars["row"]));
                if (!at) {
                    return StepResult::fail("no point in the picture where a click picks the object");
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
                const auto at = d.pickablePointOf(nodeOfRow(d.vars["row"]));
                if (!at) {
                    return StepResult::fail("no point in the picture where a click picks the object");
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
            .expect("a note made on an object with Space + click is anchored to a world point on that object, it shows in "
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
            .step("fly sideways", [](Driver& d) { return d.holdKey("D", 10); })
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
            .step("fly aside", [](Driver& d) { return d.holdKey("D", 14); })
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
            .step("fly back (S)", [](Driver& d) { return d.holdKey("S", 6); })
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
    // Frame and the clean view on; with those, the fly keys, the viewpoint menu and the notes did nothing.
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
            return fmt::format("holding a fly key over the viewport did not move the camera (the viewport shows the "
                               "\"{}\" view)",
                               d.viewportMode());
        }
        return std::nullopt;
    };

    out.push_back(
        T("inspect.owner-prefs-fly-keys", "inspect", "With an Output Frame preview mode and the clean view saved, WASD still flies")
            .screen("Inspect > Viewport")
            .component("keyboard fly-through, preferences")
            .expect("with the preferences the owner keeps (canvas preview mode Output Frame, clean view on), Inspect shows "
                    "its free viewpoint and holding W over the viewport moves it")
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
            .step("hold W", [](Driver& d) { return d.holdKey("W", 15); })
            .frames("settle", 4)
            .check("the camera moved", poseMoved)
            .cleanup("default preferences", defaultState)
            .take());

    out.push_back(
        T("inspect.owner-prefs-leave-film", "inspect", "The viewpoint menu leaves the film's camera for the free viewpoint, and goes back")
            .screen("Inspect > Viewport toolbar")
            .component("viewpoint menu, preferences")
            .expect("with the owner's preferences and the viewport on the film's camera, choosing Editor viewpoint from the "
                    "toolbar's menu shows the free viewpoint, which WASD move; choosing Film camera shows the film "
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
            .step("hold D", [](Driver& d) { return d.holdKey("D", 15); })
            .frames("settle", 4)
            .check("WASD move the free viewpoint", poseMoved)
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
                          .expect("with the clean view on, a note is still taken: Space + click on an object, "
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

    // ADR-2892. Inspect's free viewpoint renders through the film's keyed output grade, so a film that fades in from
    // black showed nothing at 0:00. The viewpoint is for looking at the world: it must never take the film's fade.
    // The film view of the same frame stays black (that is the film).
    out.push_back(
        T("inspect.editor-viewpoint-ignores-film-fade", "inspect", "The free viewpoint shows the world while the film is fading in from black")
            .screen("Inspect > Viewport")
            .component("viewport, output grade")
            .expect("with post/grade/gain keyed 0 at the playhead (a fade-in), the free viewpoint still shows a lit picture "
                    "and the film view of the same frame is black")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("a fade-in keyed on the output grade, playhead at 0", [](Driver& d) {
                std::string err;
                (void)d.callTool("sequencer.add_keyframe", {{"target", "post/grade/gain"}, {"time", 0.0}, {"value", {0.0, 0.0, 0.0}}}, &err);
                if (!err.empty()) {
                    return StepResult::fail("could not key the grade: " + err);
                }
                (void)d.callTool("sequencer.add_keyframe", {{"target", "post/grade/gain"}, {"time", 600.0}, {"value", {1.0, 1.0, 1.0}}}, &err);
                (void)d.callTool("sequencer.set_playhead", {{"seconds", 0.0}}, &err);
                return err.empty() ? StepResult::done() : StepResult::fail("keying failed: " + err);
            })
            .step("go to Inspect", goInspect)
            .step("film viewpoint, clean view (a project's light and camera glyphs are drawn over the picture, not part of it)",
                  [](Driver& d) {
                      d.setCleanView(true);
                      d.setViewportMode("film");
                      return StepResult::done();
                  })
            .frames("render", 30)
            .check("the film picture is read at 0:00 (the fade is in effect)", [](Driver& d) -> std::optional<std::string> {
                const auto s = d.pictureStats();
                if (!s.ok) {
                    return std::string("cannot read the film picture");
                }
                d.setNum("filmMean", s.mean);
                return std::nullopt;
            })
            .step("free viewpoint", [](Driver& d) {
                d.setViewportMode("editor");
                return StepResult::done();
            })
            .frames("render", 30)
            .check("the world is visible from the free viewpoint", [](Driver& d) -> std::optional<std::string> {
                const auto s = d.pictureStats();
                if (!s.ok || s.mean < 0.002) {
                    return fmt::format("the free viewpoint is black during the film's fade-in (mean {:.4f})", s.mean);
                }
                // The film is black: nothing, or at most the film's own grain, which a project that has any lifts a
                // black frame to about 1% (Neon Dreams: 0.011). Against the world it is an order of magnitude down.
                const double film = d.num("filmMean");
                if (film > 0.002 && film > 0.1 * s.mean) {
                    return fmt::format("the film view is not black at the start of a fade-in (mean {:.4f}, the free viewpoint "
                                       "{:.4f})", film, s.mean);
                }
                return std::nullopt;
            })
            .cleanup("take the fade off", [](Driver& d) {
                std::string err;
                (void)d.callTool("sequencer.remove_track", {{"target", "post/grade/gain"}}, &err);
                d.setCleanView(false);
                d.setViewportMode("film");
                return StepResult::done();
            })
            .take());

    // ADR-2894. A click on an outline row glided to the object but kept the camera's heading and height, so a camera that
    // stood below the object looked up at it from under its deck. It now frames the object centred, from above.
    out.push_back(
        T("inspect.outline-click-frames-cleanly", "inspect", "A click on an outline row frames the object centred and from above, even from below it")
            .screen("Inspect > Outline, Viewport")
            .component("outline row, viewport camera")
            .expect("after a click on an object's row the object is at the centre of the picture, the camera is above the "
                    "object's base and looks down onto it, whatever side and height the camera started from")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("free viewpoint", [](Driver& d) {
                d.setViewportMode("editor");
                return StepResult::done();
            })
            .frames("settle", 20)
            .step("an object row", pickFramableRow, 30.0)
            .step("put the camera below the object, looking up at it", [](Driver& d) {
                const Driver::Sphere s = d.nodeSphere(nodeOfRow(d.vars["row"]));
                if (!s.ok) {
                    return StepResult::fail("the node has no bounds");
                }
                const float r = std::max(s.radius, 0.5f);
                Driver::Pose p;
                p.eye = {s.centre[0] + r * 3.0f, s.centre[1] - r * 1.5f - 1.0f, s.centre[2] + r * 3.0f};
                p.target = s.centre;
                d.setViewportPose(p);
                return StepResult::done();
            })
            .frames("settle", 10)
            .step("click the row", [](Driver& d) { return d.click(byId(kOutline, d.vars["row"])); })
            .frames("the camera arrives", 80)
            .check("the object is at the centre of the picture", [](Driver& d) -> std::optional<std::string> {
                const auto at = d.screenPointOf(nodeOfRow(d.vars["row"]));
                if (!at) {
                    return std::string("the object is not in the picture after the click");
                }
                const auto c = d.canvasCentre();
                if (std::abs((*at)[0] - c[0]) > 40.0f || std::abs((*at)[1] - c[1]) > 40.0f) {
                    return fmt::format("the object is at ({:.0f}, {:.0f}) in the picture; its centre is ({:.0f}, {:.0f})",
                                       (*at)[0], (*at)[1], c[0], c[1]);
                }
                return std::nullopt;
            })
            .check("the camera is above the object's base, looking down onto it", [](Driver& d) -> std::optional<std::string> {
                const Driver::Sphere s = d.nodeSphere(nodeOfRow(d.vars["row"]));
                const auto p = d.viewportPose();
                if (p.eye[1] < s.centre[1] - s.radius) {
                    return fmt::format("the camera is at height {:.2f}, below the object's base {:.2f}", p.eye[1], s.centre[1] - s.radius);
                }
                if (p.target[1] >= p.eye[1]) {
                    return std::string("the camera looks level or up at the object, not down onto it");
                }
                return std::nullopt;
            })
            .take());

    // ADR-2895. Inspect docks the transport strip Edit has under its viewport (one function draws both): play, scrub and
    // rate with the pointer, also in the clean view.
    out.push_back(
        T("inspect.transport-strip", "inspect", "Inspect has Edit's transport strip under the viewport: play, scrub, rate, in the clean view too")
            .screen("Inspect > Transport")
            .component("transport strip")
            .expect("Play starts the transport, a drag on the scrub bar moves the playhead, the rate menu changes the speed; "
                    "all of it with the clean view on")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("clean view on, transport stopped at 0", [](Driver& d) {
                d.setCleanView(true);
                std::string err;
                // The fixture has no length of its own: a key at 0 and at 60 s (the field of view, left as it is) gives it one.
                (void)d.callTool("sequencer.add_keyframe", {{"target", "camera/fov"}, {"time", 0.0}}, &err);
                (void)d.callTool("sequencer.add_keyframe", {{"target", "camera/fov"}, {"time", 60.0}}, &err);
                (void)d.callTool("sequencer.set_playhead", {{"seconds", 0.0}}, &err);
                return StepResult::done();
            })
            .frames("settle", 20)
            .click("Play", byId(kInspectTransport, "##play"))
            .frames("plays", 10)
            .check("the transport is playing", [](Driver& d) -> std::optional<std::string> {
                return d.transportNow().playing ? std::nullopt : std::optional<std::string>("Play did not start the transport");
            })
            .click("Pause", byId(kInspectTransport, "##pause"))
            .frames("pauses", 6)
            .step("drag the scrub bar to the middle", [](Driver& d) {
                const Item* bar = d.find(byId(kInspectTransport, "##scrub"));
                if (bar == nullptr) {
                    return StepResult::fail("the strip has no scrub bar");
                }
                const float y = (bar->rect.y0 + bar->rect.y1) * 0.5f;
                return d.drag(bar->rect.x0 + 4.0f, y, (bar->rect.x0 + bar->rect.x1) * 0.5f, y, 10);
            })
            .frames("the seek lands", 40)
            .check("the playhead moved with the drag", [](Driver& d) -> std::optional<std::string> {
                const auto t = d.transportNow();
                if (t.duration <= 0.0) {
                    return std::string("the project has no length to scrub");
                }
                if (t.position < t.duration * 0.25 || t.position > t.duration * 0.75) {
                    return fmt::format("after dragging to the middle the playhead is at {:.2f} s of {:.2f}", t.position, t.duration);
                }
                return std::nullopt;
            })
            .step("open the rate menu", [](Driver& d) {
                const Item* loop = d.find(byId(kInspectTransport, "##loop"));
                if (loop == nullptr) {
                    return StepResult::fail("the strip has no loop button");
                }
                for (const Item& it : d.items().items()) {
                    if (it.window.find("inspect.transport") != std::string::npos && !it.labelled && it.reachable() &&
                        it.rect.x0 > loop->rect.x1 && it.rect.x1 - it.rect.x0 < 90.0f) {
                        return d.clickAt(it.centre().x, it.centre().y);
                    }
                }
                return StepResult::fail("the strip has no rate menu");
            })
            .frames("opens", 3)
            .click("2x", exactly("##Combo_", "2x"))
            .frames("applies", 4)
            .check("the speed is 2x", [](Driver& d) -> std::optional<std::string> {
                return std::abs(d.transportNow().rate - 2.0) < 1e-6 ? std::nullopt
                                                                    : std::optional<std::string>("the rate menu did not set 2x");
            })
            .cleanup("back to normal", [](Driver& d) {
                d.setCleanView(false);
                std::string err;
                (void)d.callTool("sequencer.set_playhead", {{"seconds", 0.0}}, &err);
                (void)d.callTool("sequencer.remove_track", {{"target", "camera/fov"}}, &err);
                d.setTransportRate(1.0);
                return StepResult::done();
            })
            .take());

    // ADR-2898, ADR-3169. In Inspect a left-drag off the gizmo (and Cmd + left-drag) turns the free camera in place; a click
    // that never travels does nothing to the camera; the right and middle buttons do not turn it.
    {
        enum class How : std::uint8_t { Left, Cmd, Right, Middle };
        struct Case {
            const char* id;
            const char* title;
            How how;
            bool clean;
            bool click; // press and release without travel
            bool turns; // the gesture turns the camera
        };
        for (const Case c : {Case{"inspect.left-drag-looks", "A left-drag turns the free camera in place", How::Left, false, false, true},
                             Case{"inspect.left-drag-looks-clean", "A left-drag turns the free camera in the clean view", How::Left, true, false, true},
                             Case{"inspect.left-click-does-not-look", "A left-click without travel leaves the camera alone", How::Left, false, true, false},
                             Case{"inspect.cmd-drag-looks", "Cmd + left-drag turns the free camera in place", How::Cmd, false, false, true},
                             Case{"inspect.cmd-drag-looks-clean", "Cmd + left-drag turns the free camera in the clean view", How::Cmd, true, false, true},
                             Case{"inspect.cmd-click-does-nothing", "A Cmd-click without travel leaves the camera alone", How::Cmd, false, true, false},
                             Case{"inspect.right-drag-does-nothing", "A right-drag no longer turns the camera, and opens no menu", How::Right, false, false, false},
                             Case{"inspect.middle-drag-does-nothing", "A middle-drag does nothing to the camera", How::Middle, false, false, false}}) {
            out.push_back(
                T(c.id, "inspect", c.title)
                    .screen("Inspect > Viewport")
                    .component("viewport camera")
                    .expect(c.turns ? "the gesture turns the camera about its own position, stays on the free viewpoint and selects nothing"
                                    : "the gesture leaves the camera exactly where it was, and no menu opens")
                    .tag("real-input")
                    .step("project", needProject, 20.0)
                    .step("go to Inspect", goInspect)
                    .step("free viewpoint", [c](Driver& d) {
                        d.setViewportMode("editor");
                        d.setCleanView(c.clean);
                        d.store().clearSelection();
                        return StepResult::done();
                    })
                    .frames("settle", 20)
                    .step("the heading before", [](Driver& d) {
                        const auto p = d.viewportPose();
                        d.setNum("yaw0", std::atan2(p.target[0] - p.eye[0], p.target[2] - p.eye[2]));
                        d.setNum("ex", p.eye[0]);
                        d.setNum("ey", p.eye[1]);
                        d.setNum("ez", p.eye[2]);
                        return StepResult::done();
                    })
                    .step("the gesture", [c](Driver& d) {
                        const auto ctr = d.canvasCentre();
                        const float y = ctr[1] + 80.0f;
                        const float x1 = c.click ? ctr[0] - 60.0f : ctr[0] + 140.0f;
                        const int steps = c.click ? 0 : 12;
                        switch (c.how) {
                        case How::Right: return d.dragRight(ctr[0] - 60.0f, y, x1, y, steps);
                        case How::Middle: return d.dragButton(2, ctr[0] - 60.0f, y, x1, y, steps);
                        case How::Cmd: return d.cmdDrag(ctr[0] - 60.0f, y, x1, y, steps);
                        case How::Left: break;
                        }
                        return d.drag(ctr[0] - 60.0f, y, x1, y, steps);
                    })
                    .frames("settle", 10)
                    .check("the camera did what the gesture asks", [c](Driver& d) -> std::optional<std::string> {
                        const auto p = d.viewportPose();
                        const double turned = std::abs(std::atan2(p.target[0] - p.eye[0], p.target[2] - p.eye[2]) - d.num("yaw0"));
                        if (!c.turns) {
                            return turned < 0.001 ? std::nullopt : std::optional<std::string>("the gesture turned the camera");
                        }
                        if (turned < 0.05) {
                            return std::string("the drag did not turn the camera");
                        }
                        if (std::abs(p.eye[0] - d.num("ex")) + std::abs(p.eye[1] - d.num("ey")) + std::abs(p.eye[2] - d.num("ez")) > 0.01) {
                            return std::string("the drag moved the camera's position; it should turn about it");
                        }
                        if (d.viewportMode() != "editor") {
                            return fmt::format("the viewpoint is '{}', not the free camera", d.viewportMode());
                        }
                        if (!d.store().workspace.project.selection.empty()) {
                            return std::string("the drag selected something");
                        }
                        return std::nullopt;
                    })
                    .check("no menu opened", [](Driver& d) -> std::optional<std::string> {
                        for (const Item& it : d.items().items()) {
                            if (it.label.find("Add note here") != std::string::npos && it.reachable()) {
                                return std::string("a menu opened at the end of a drag");
                            }
                        }
                        return std::nullopt;
                    })
                    .cleanup("clean view off", [](Driver& d) {
                        d.setCleanView(false);
                        return StepResult::done();
                    })
                    .take());
        }
    }

    // A click selects, as it always did; a drag with Shift held draws a selection box (a plain drag now looks).
    out.push_back(
        T("inspect.left-click-selects", "inspect", "A left-click on an object in Inspect selects it and leaves the camera alone")
            .screen("Inspect > Viewport")
            .component("viewport selection")
            .expect("a left-click (no drag, no modifier) on an object selects it, and the camera does not turn")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("free viewpoint, clean view off", [](Driver& d) {
                d.setViewportMode("editor");
                d.setCleanView(false);
                return StepResult::done();
            })
            .frames("settle", 20)
            .step("the largest object row", pickLargeRow)
            .step("click it (frames it)", [](Driver& d) { return d.click(byId(kOutline, d.vars["row"])); })
            .frames("the camera arrives", 80)
            .step("clear the selection", [](Driver& d) {
                d.store().clearSelection();
                const auto p = d.viewportPose();
                d.setNum("yaw0", std::atan2(p.target[0] - p.eye[0], p.target[2] - p.eye[2]));
                return StepResult::done();
            })
            .frames("settle", 6)
            .step("point at the object", [](Driver& d) {
                const auto at = d.pickablePointOf(nodeOfRow(d.vars["row"]));
                if (!at) {
                    return StepResult::fail("no point in the picture where a click picks the object");
                }
                return d.moveTo((*at)[0], (*at)[1]);
            })
            .frames("the pointer settles", 10)
            .step("click the object", [](Driver& d) {
                const auto at = d.pickablePointOf(nodeOfRow(d.vars["row"]));
                if (!at) {
                    return StepResult::fail("no point in the picture where a click picks the object");
                }
                return d.clickAt((*at)[0], (*at)[1]);
            })
            .frames("the pick", 90)
            .check("it is selected and the camera did not turn", [](Driver& d) -> std::optional<std::string> {
                if (d.store().workspace.project.selection.empty()) {
                    return std::string("a click on the object selected nothing");
                }
                const auto p = d.viewportPose();
                if (std::abs(std::atan2(p.target[0] - p.eye[0], p.target[2] - p.eye[2]) - d.num("yaw0")) > 0.001) {
                    return std::string("a click turned the camera");
                }
                return std::nullopt;
            })
            .take());

    out.push_back(
        T("inspect.shift-drag-box-selects", "inspect", "A Shift-drag over an object in Inspect box-selects it")
            .screen("Inspect > Viewport")
            .component("viewport selection")
            .expect("a left-drag with Shift held round an object selects it and leaves the camera alone")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("free viewpoint, clean view off", [](Driver& d) {
                d.setViewportMode("editor");
                d.setCleanView(false);
                return StepResult::done();
            })
            .frames("settle", 20)
            .step("an object row", pickFramableRow, 30.0)
            .step("click it (frames it)", [](Driver& d) { return d.click(byId(kOutline, d.vars["row"])); })
            .frames("the camera arrives", 80)
            .step("clear the selection", [](Driver& d) {
                d.store().clearSelection();
                const auto p = d.viewportPose();
                d.setNum("yaw0", std::atan2(p.target[0] - p.eye[0], p.target[2] - p.eye[2]));
                return StepResult::done();
            })
            .frames("settle", 6)
            .step("Shift-drag a box round it", [](Driver& d) {
                const auto at = d.screenPointOf(nodeOfRow(d.vars["row"]));
                if (!at) {
                    return StepResult::fail("the object is not in the picture");
                }
                return d.dragHeld("Shift", (*at)[0] - 60.0f, (*at)[1] - 60.0f, (*at)[0] + 60.0f, (*at)[1] + 60.0f, 10);
            })
            .frames("the box lands", 20)
            .check("it is selected and the camera did not turn", [](Driver& d) -> std::optional<std::string> {
                if (d.store().workspace.project.selection.empty()) {
                    return std::string("a Shift-drag round the object selected nothing");
                }
                const auto p = d.viewportPose();
                if (std::abs(std::atan2(p.target[0] - p.eye[0], p.target[2] - p.eye[2]) - d.num("yaw0")) > 0.001) {
                    return std::string("a Shift-drag turned the camera");
                }
                return std::nullopt;
            })
            .take());

    // A drag that starts on the gizmo moves the object; it does not look.
    out.push_back(
        T("inspect.gizmo-drag-transforms-not-looks", "inspect", "A drag that starts on the gizmo moves the object and does not turn the camera")
            .screen("Inspect > Viewport")
            .component("viewport gizmo")
            .expect("pressing on a move-gizmo arm and dragging moves the selected object and leaves the camera where it was")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("free viewpoint, clean view off", [](Driver& d) {
                d.setViewportMode("editor");
                d.setCleanView(false);
                d.setEditorTool("move");
                return StepResult::done();
            })
            .frames("settle", 20)
            .step("an object row", pickFramableRow, 30.0)
            .step("click it (selects and frames it)", [](Driver& d) { return d.click(byId(kOutline, d.vars["row"])); })
            .frames("the camera arrives, the gizmo shows", 90)
            .step("note the object and the camera", [](Driver& d) {
                const Driver::Sphere sp = d.nodeSphere(nodeOfRow(d.vars["row"]));
                if (!sp.ok) {
                    return StepResult::fail("the object has no place to compare");
                }
                for (int i = 0; i < 3; ++i) {
                    d.setNum("c" + std::to_string(i), sp.centre[static_cast<std::size_t>(i)]);
                }
                const auto p = d.viewportPose();
                d.setNum("yaw0", std::atan2(p.target[0] - p.eye[0], p.target[2] - p.eye[2]));
                return StepResult::done();
            })
            .step("point at a gizmo arm", [](Driver& d) {
                const auto at = d.gizmoHandlePoint();
                if (!at) {
                    return StepResult::fail("no gizmo arm to grab: the selection shows no gizmo");
                }
                return d.moveTo((*at)[0], (*at)[1]);
            })
            .frames("the arm lights", 8)
            .step("drag along a gizmo arm", [](Driver& d) {
                const auto at = d.gizmoHandlePoint();
                if (!at) {
                    return StepResult::fail("no gizmo arm to grab: the selection shows no gizmo");
                }
                return d.drag((*at)[0], (*at)[1], (*at)[0] + 70.0f, (*at)[1] - 20.0f, 10);
            })
            .frames("settle", 12)
            .check("the object moved and the camera did not turn", [](Driver& d) -> std::optional<std::string> {
                const Driver::Sphere sp = d.nodeSphere(nodeOfRow(d.vars["row"]));
                const float moved = std::abs(sp.centre[0] - static_cast<float>(d.num("c0"))) +
                                    std::abs(sp.centre[1] - static_cast<float>(d.num("c1"))) +
                                    std::abs(sp.centre[2] - static_cast<float>(d.num("c2")));
                if (moved < 0.01f) {
                    return std::string("a drag on the gizmo did not move the object");
                }
                const auto p = d.viewportPose();
                if (std::abs(std::atan2(p.target[0] - p.eye[0], p.target[2] - p.eye[2]) - d.num("yaw0")) > 0.001) {
                    return std::string("a drag on the gizmo turned the camera");
                }
                return std::nullopt;
            })
            .cleanup("undo the move", [](Driver& d) {
                return d.key("Cmd+Z");
            })
            .take());

    // ADR-3169. Space + click and Space + drag make a note; Space does not play the transport while it is held over the
    // picture; a tap of Space still does.
    out.push_back(
        withSceneNote(T("inspect.space-click-notes-without-playing", "inspect", "Space + click on an object makes a note there; the camera stays and nothing plays")
                          .screen("Inspect > Viewport")
                          .component("notes, viewport")
                          .expect("Space + click on an object opens a note field, Enter adds a note anchored on it; the camera did not turn, "
                                  "and the transport did not start while Space was held")
                          .tag("real-input")
                          .step("project", needProject, 20.0)
                          .step("go to Inspect", goInspect)
                          .step("free viewpoint, stopped", [](Driver& d) {
                              d.setViewportMode("editor");
                              d.setPlaying(false);
                              return StepResult::done();
                          })
                          .frames("settle", 20),
                      false)
            .check("the transport did not play", [](Driver& d) -> std::optional<std::string> {
                return d.engine()->isPlaying() ? std::optional<std::string>("Space over the picture started the transport")
                                               : std::nullopt;
            })
            .cleanup("notes cleared", [](Driver& d) {
                d.clearNotes();
                return StepResult::done();
            })
            .take());

    out.push_back(
        T("inspect.space-drag-notes-a-region", "inspect", "Space + drag makes a note and does not turn the camera or select")
            .screen("Inspect > Viewport")
            .component("notes, viewport")
            .expect("Space + drag across the picture opens a note field; Enter adds a scene note; the camera did not turn and "
                    "nothing was selected")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("free viewpoint, no notes", [](Driver& d) {
                d.setViewportMode("editor");
                d.setCleanView(false);
                d.clearNotes();
                d.store().clearSelection();
                d.setEditorTool("move");
                return StepResult::done();
            })
            .key("Escape (nothing has the keyboard)", "Escape")
            .frames("settle", 20)
            .step("the heading before", [](Driver& d) {
                const auto p = d.viewportPose();
                d.setNum("yaw0", std::atan2(p.target[0] - p.eye[0], p.target[2] - p.eye[2]));
                return StepResult::done();
            })
            .step("point at the picture", [](Driver& d) {
                const auto c = d.canvasCentre();
                return d.moveTo(c[0] - 80.0f, c[1] - 50.0f);
            })
            .frames("the picture is hovered", 8)
            .step("Space + drag a box", [](Driver& d) {
                const auto c = d.canvasCentre();
                return d.dragHeld("Space", c[0] - 80.0f, c[1] - 50.0f, c[0] + 80.0f, c[1] + 50.0f, 10);
            })
            .frames("the field opens", 6)
            .check("a note field is open", [](Driver& d) -> std::optional<std::string> {
                return d.create()->notes().composing() ? std::nullopt
                                                       : std::optional<std::string>("Space + drag opened no note field");
            })
            .step("type the note", [](Driver& d) { return d.typeText("a region"); })
            .key("Enter adds it", "Enter")
            .frames("the note is added", 10)
            .check("a note was made, the camera did not turn, nothing is selected", [](Driver& d) -> std::optional<std::string> {
                if (d.create()->model().notes().live().size() != 1) {
                    return fmt::format("{} notes, expected 1", d.create()->model().notes().live().size());
                }
                const auto p = d.viewportPose();
                if (std::abs(std::atan2(p.target[0] - p.eye[0], p.target[2] - p.eye[2]) - d.num("yaw0")) > 0.001) {
                    return std::string("Space + drag turned the camera");
                }
                if (!d.store().workspace.project.selection.empty()) {
                    return std::string("Space + drag selected something");
                }
                return std::nullopt;
            })
            .cleanup("notes cleared", [](Driver& d) {
                d.clearNotes();
                return StepResult::done();
            })
            .take());

    out.push_back(
        T("inspect.space-tap-plays-over-viewport", "inspect", "A tap of Space over the viewport still plays and pauses")
            .screen("Inspect > Viewport")
            .component("transport keys")
            .expect("Space pressed and released with no click between plays the transport; again, it pauses")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("stopped, pointer on the picture", [](Driver& d) {
                d.setPlaying(false);
                const auto c = d.canvasCentre();
                return d.moveTo(c[0], c[1] + 60.0f);
            })
            .key("Escape (nothing has the keyboard)", "Escape")
            .frames("settle", 10)
            .key("Space", "Space")
            .frames("settle", 6)
            .check("playing", [](Driver& d) -> std::optional<std::string> {
                return d.engine()->isPlaying() ? std::nullopt : std::optional<std::string>("a tap of Space did not play");
            })
            .key("Space again", "Space")
            .frames("settle", 6)
            .check("paused", [](Driver& d) -> std::optional<std::string> {
                return !d.engine()->isPlaying() ? std::nullopt : std::optional<std::string>("a second tap of Space did not pause");
            })
            .cleanup("stop the transport", [](Driver& d) {
                d.setPlaying(false);
                return StepResult::done();
            })
            .take());

    // ADR-3169. A right-click on the picture opens a menu: Frame selection, Add note here, Reset view.
    out.push_back(
        T("inspect.right-click-menu", "inspect", "A right-click on the viewport opens a menu whose three items work")
            .screen("Inspect > Viewport")
            .component("viewport menu")
            .expect("right-click offers Frame selection, Add note here and Reset view; Frame selection brings the selected object into "
                    "view, Add note here opens a note field at the click, Reset view frames everything")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", goInspect)
            .step("free viewpoint, no notes", [](Driver& d) {
                d.setViewportMode("editor");
                d.setCleanView(false);
                d.clearNotes();
                return StepResult::done();
            })
            .frames("settle", 20)
            .step("an object row", pickFramableRow, 30.0)
            .step("click it (selects and frames it)", [](Driver& d) { return d.click(byId(kOutline, d.vars["row"])); })
            .frames("the camera arrives", 80)
            .step("fly aside", [](Driver& d) { return d.holdKey("D", 40); })
            .frames("settle", 6)
            .step("right-click the picture", [](Driver& d) {
                const auto c = d.canvasCentre();
                return d.clickAt(c[0], c[1] + 120.0f, 1);
            })
            .frames("the menu opens", 6)
            .check("the menu has its three items", [](Driver& d) -> std::optional<std::string> {
                int found = 0;
                for (const Item& it : d.items().items()) {
                    if (it.reachable() && (it.label.find("Frame selection") == 0 || it.label.find("Add note here") == 0 ||
                                           it.label.find("Reset view") == 0)) {
                        ++found;
                    }
                }
                return found == 3 ? std::nullopt : std::optional<std::string>(fmt::format("the menu shows {} of its 3 items", found));
            })
            .step("note how far the object is from the middle of the picture", [](Driver& d) {
                const auto at = d.screenPointOf(nodeOfRow(d.vars["row"]));
                const auto c = d.canvasCentre();
                d.setNum("off0", at ? std::abs((*at)[0] - c[0]) + std::abs((*at)[1] - c[1]) : 1.0e6);
                return StepResult::done();
            })
            .click("Frame selection", in("##Popup_", "Frame selection"))
            .frames("the camera glides", 80)
            .check("the selected object is back in the middle", [](Driver& d) -> std::optional<std::string> {
                const auto at = d.screenPointOf(nodeOfRow(d.vars["row"]));
                const auto c = d.canvasCentre();
                const double off = at ? std::abs((*at)[0] - c[0]) + std::abs((*at)[1] - c[1]) : 1.0e6;
                return off < std::max(d.num("off0") * 0.5, 40.0)
                           ? std::nullopt
                           : std::optional<std::string>("Frame selection did not bring the selected object into view");
            })
            .step("right-click the object", [](Driver& d) {
                const auto at = d.screenPointOf(nodeOfRow(d.vars["row"]));
                if (!at) {
                    return StepResult::fail("the object is not in the picture");
                }
                return d.clickAt((*at)[0], (*at)[1], 1);
            })
            .frames("the menu opens", 6)
            .click("Add note here", in("##Popup_", "Add note here"))
            .frames("the field opens", 6)
            .check("a note field is open", [](Driver& d) -> std::optional<std::string> {
                return d.create()->notes().composing() ? std::nullopt
                                                       : std::optional<std::string>("Add note here opened no note field");
            })
            .step("type the note", [](Driver& d) { return d.typeText("from the menu"); })
            .key("Enter adds it", "Enter")
            .frames("the note is added", 10)
            .check("a scene note was made", [](Driver& d) -> std::optional<std::string> {
                const Driver::SceneNote n = d.newestSceneNote();
                return n.ok ? std::nullopt : std::optional<std::string>("the menu's note has no place in the scene");
            })
            .step("fly aside again", [](Driver& d) { return d.holdKey("D", 14); })
            .frames("settle", 6)
            .step("note the pose", [](Driver& d) {
                const auto p = d.viewportPose();
                d.setNum("ex", p.eye[0]);
                d.setNum("ey", p.eye[1]);
                d.setNum("ez", p.eye[2]);
                return StepResult::done();
            })
            .step("right-click the picture again", [](Driver& d) {
                const auto c = d.canvasCentre();
                return d.clickAt(c[0] + 200.0f, c[1] + 120.0f, 1);
            })
            .frames("the menu opens", 6)
            .click("Reset view", in("##Popup_", "Reset view"))
            .frames("the camera glides", 80)
            .check("the view moved", [](Driver& d) -> std::optional<std::string> {
                const auto p = d.viewportPose();
                const float moved = std::abs(p.eye[0] - static_cast<float>(d.num("ex"))) + std::abs(p.eye[1] - static_cast<float>(d.num("ey"))) +
                                    std::abs(p.eye[2] - static_cast<float>(d.num("ez")));
                return moved > 0.05f ? std::nullopt : std::optional<std::string>("Reset view left the camera where it was");
            })
            .cleanup("notes cleared", [](Driver& d) {
                d.clearNotes();
                return StepResult::done();
            })
            .take());

    // Advanced's viewports are unchanged: the right button still turns the camera there.
    out.push_back(
        T("inspect.advanced-right-drag-looks", "inspect", "In Advanced, a right-drag in the viewport still turns the camera")
            .screen("Advanced > Viewport")
            .component("viewport camera")
            .expect("a right-drag over the Advanced viewport changes the camera's heading")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .frames("settle", 30)
            .step("the heading before", [](Driver& d) {
                const auto p = d.viewportPose();
                d.setNum("yaw0", std::atan2(p.target[0] - p.eye[0], p.target[2] - p.eye[2]));
                return StepResult::done();
            })
            .step("right-drag", [](Driver& d) {
                const auto ctr = d.canvasCentre();
                return d.dragRight(ctr[0] - 60.0f, ctr[1] + 60.0f, ctr[0] + 140.0f, ctr[1] + 60.0f, 12);
            })
            .frames("settle", 10)
            .check("the camera turned", [](Driver& d) -> std::optional<std::string> {
                const auto p = d.viewportPose();
                return std::abs(std::atan2(p.target[0] - p.eye[0], p.target[2] - p.eye[2]) - d.num("yaw0")) > 0.05
                           ? std::nullopt
                           : std::optional<std::string>("a right-drag in Advanced did not turn the camera");
            })
            .take());
}

} // namespace avgen::app::e2e
