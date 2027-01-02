// Studio E2E: a show (ADR-3343). The editor's viewpoint is moved by hand, the show is started with the keys a person
// uses, and the frame drawn, its size and the picture under the monitor are checked; leaving puts the viewpoint back.

#include "app/e2e/tests_common.hpp"

#include "app/engine.hpp"
#include "core/log.hpp"
#include "scene/composition.hpp"
#include "ui/e2e/e2e_logic.hpp"
#include "ui/studio/store.hpp"

#include <fmt/format.h>

#include <array>

#include <cstdlib>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <fstream>
#include <sstream>
#include <vector>

namespace avgen::app::e2e {

namespace {

constexpr const char* kCanvas = "###inspect.canvas";
constexpr const char* kGoLive = "###perform.golive";

// The sheet refuses to go live while the project has unsaved changes until the person picks one of its two ways out, and
// an earlier test in a full run has usually edited the project. A person would pick "Go live unsaved"; so does the test.
std::vector<StepFn> confirmGoLiveParts() {
    return {[](Driver& x) {
                // The sheet takes a few frames to appear after the chord; until its Go Live button is drawn there is
                // nothing to decide.
                if (x.workspace() != "perform" && x.find(exactly(kGoLive, "Go live")) == nullptr) {
                    return StepResult::running("waiting for the sheet");
                }
                return StepResult::done();
            },
            [](Driver& x) {
                if (x.workspace() != "perform" && x.find(in(kGoLive, "Go live unsaved")) != nullptr) {
                    return x.click(in(kGoLive, "Go live unsaved"));
                }
                return StepResult::done("nothing to choose");
            },
            [](Driver& x) { return x.wait(6); },
            [](Driver& x) {
                return x.workspace() == "perform" ? StepResult::done("live") : x.click(exactly(kGoLive, "Go live"));
            }};
}
// A show plays the film, and leaving it does not stop the transport (the person chooses). The next test in a full run
// starts from a stopped transport, so a test that went live stops it on the way out.
StepResult confirmGoLive(Driver& d) {
    if (d.workspace() == "perform") {
        return StepResult::done("no sheet");
    }
    return d.seq(confirmGoLiveParts());
}
constexpr const char* kPerform = "###perform.body";

// The menu beside Perform has a picture for a label, so it is found by its id.
Query byPartOfId(std::string window, std::string part) {
    Query q = in(std::move(window), std::move(part));
    q.fullLabel = true;
    return q;
}

float apart(const std::array<float, 3>& a, const std::array<float, 3>& b) {
    float sum = 0.0f;
    for (std::size_t i = 0; i < 3; ++i) {
        sum += (a[i] - b[i]) * (a[i] - b[i]);
    }
    return std::sqrt(sum);
}

void keep(Driver& d, const std::string& name, const Driver::Pose& p) {
    for (std::size_t i = 0; i < 3; ++i) {
        d.setNum(name + "e" + std::to_string(i), p.eye[i]);
        d.setNum(name + "t" + std::to_string(i), p.target[i]);
    }
}

Driver::Pose kept(Driver& d, const std::string& name) {
    Driver::Pose p;
    for (std::size_t i = 0; i < 3; ++i) {
        p.eye[i] = static_cast<float>(d.num(name + "e" + std::to_string(i)));
        p.target[i] = static_cast<float>(d.num(name + "t" + std::to_string(i)));
    }
    return p;
}

bool same(const Driver::Pose& a, const Driver::Pose& b) { return apart(a.eye, b.eye) < 0.01f && apart(a.target, b.target) < 0.01f; }

std::string where(const Driver::Pose& p) { return fmt::format("({:.2f}, {:.2f}, {:.2f})", p.eye[0], p.eye[1], p.eye[2]); }


// A toast with these words was raised.
// The live target has the frame's shape.
std::optional<std::string> shapeOf(std::array<std::uint32_t, 2> target, std::array<std::uint32_t, 2> frame) {
    if (target[0] == 0 || target[1] == 0 || frame[1] == 0 ||
        std::abs(static_cast<double>(target[0]) / target[1] - static_cast<double>(frame[0]) / frame[1]) > 0.01) {
        return fmt::format("the picture is drawn {}x{}; wanted the shape of {}x{}", target[0], target[1], frame[0], frame[1]);
    }
    return std::nullopt;
}

bool toasted(Driver& d, std::string_view words) {
    const auto& notes = d.store().notifications.history;
    return std::any_of(notes.begin(), notes.end(), [&](const auto& n) {
        return n.toast && n.title.find(words) != std::string::npos;
    });
}

} // namespace

StepResult stopTransport(Driver& d) {
    if (Engine* engine = d.engine(); engine != nullptr && engine->isPlaying()) {
        d.note("the show left the transport playing; stopped it");
        engine->stop();
    }
    return StepResult::done();
}

StepResult goLiveFromAnywhere(Driver& d) {
    if (d.workspace() == "perform") {
        return StepResult::done("already");
    }
    std::vector<StepFn> parts{[](Driver& x) { return x.key("Cmd+Shift+L"); }, [](Driver& x) { return x.wait(6); }};
    for (StepFn& part : confirmGoLiveParts()) {
        parts.push_back(std::move(part));
    }
    return d.seq(parts);
}

// The sheet's two Stop buttons on a task that is still working.
TestDef stopFromSheet(const char* id, const char* title, const char* request, const char* node, const char* button,
                      bool kept) {
    const auto there = [node](Driver& d) {
        return d.engine() != nullptr && d.engine()->composition() != nullptr &&
               d.engine()->composition()->findNode(node) != nullptr;
    };
    return T(id, "perform", title)
        .screen("Create, Go live sheet")
        .component("Stop and keep, Stop and undo")
        .expect("with the assistant still working, the button stops it, and what it made is kept or undone as asked")
        .tag("real-input")
        .step("project", needProject, 20.0)
        .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
        .frames("settle", 6)
        .type("the request", byId("###create.thread", "##message"), request)
        .click("Send", exactly("###create.thread", "Send"))
        .waitFor("the assistant has made something and is still working",
                 [there](Driver& d) { return there(d) && d.store().agents.writer() != nullptr; },
                 "the marker, with the task running", 60.0)
        .key("go live", "Cmd+Shift+L")
        .frames("the sheet", 6)
        .click("stop", exactly(kGoLive, button))
        .waitFor("the assistant has stopped", [](Driver& d) { return d.store().agents.writer() == nullptr; },
                 "no task holding the writer", 60.0)
        .frames("the sheet again", 6)
        .check("what it made is kept or undone, as asked",
               [there, kept](Driver& d) -> std::optional<std::string> {
                   if (there(d) != kept) {
                       return std::string(kept ? "the marker is gone" : "the marker is still there");
                   }
                   return d.workspace() == "perform" ? std::optional<std::string>("the show started by itself")
                                                     : std::nullopt;
               })
        .click("close the sheet", exactly(kGoLive, "Cancel"))
        .take();
}

void addPerformTests(std::vector<TestDef>& out) {
    out.push_back(stopFromSheet("perform.go-live-stops-and-keeps", "Stop and keep on the Go live sheet stops a working task",
                                "GOLIVE-KEEP take your time", "e2e_golive_kept", "Stop and keep", true));
    out.push_back(stopFromSheet("perform.go-live-stops-and-undoes", "Stop and undo on the Go live sheet stops a working task",
                                "GOLIVE-UNDO take your time", "e2e_golive_undone", "Stop and undo", false));
    out.push_back(
        T("perform.save-is-refused-aloud", "perform", "Cmd+S during a show says that nothing was saved")
            .screen("Perform")
            .component("Save, toasts")
            .expect("going live and pressing Cmd+S raises a toast, over the show, saying to stop the show first")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .key("go live", "Cmd+Shift+L")
            .frames("the sheet", 6)
            .step("confirm", confirmGoLive)
            .waitFor("Perform", [](Driver& d) { return d.workspace() == "perform"; }, "the show", 20.0)
            .key("Cmd+S", "Cmd+S")
            .waitFor("it says why",
                     [](Driver& d) { return toasted(d, "Not saved: stop the show first, then save."); },
                     "the toast", 5.0)
            .click("leave", in(kPerform, "Leave Perform"))
            .step("answer the question", [](Driver& d) {
                return d.anyModal() ? d.click(in("###perform.rides", "Keep these values")) : StepResult::done("no question");
            })
            .cleanup("leave the show", [](Driver& d) {
                d.store().clearNotifications();
                return d.workspace() == "perform" ? d.click(in(kPerform, "Leave Perform")) : StepResult::done();
            })
            .cleanup("stop the film", stopTransport)
            .take());
    // A person who ends a show and presses Cmd+S straight away gets a save: the refusal is for a show that is on, not
    // for one that has just stopped.
    out.push_back(
        T("perform.save-right-after-the-show", "perform", "Cmd+S the moment a show ends saves the project")
            .screen("Perform")
            .component("Save")
            .expect("after leaving Perform, the first Cmd+S writes the project file and does not say to stop the show")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("change something",
                  [](Driver& d) {
                      std::string err;
                      (void)d.callTool("parameter.set", {{"path", "camera/fov"}, {"value", 37.25 + 0.01 * static_cast<double>(std::time(nullptr) % 100)}}, &err);
                      return err.empty() ? StepResult::done() : StepResult::fail(err);
                  })
            .waitFor("the project is unsaved", [](Driver& d) { return d.store().session.dirty(); }, "unsaved", 10.0)
            .step("note the file",
                  [](Driver& d) {
                      std::ifstream in(d.projectFile());
                      std::stringstream text;
                      text << in.rdbuf();
                      d.vars["fileBefore"] = text.str();
                      d.store().clearNotifications();
                      return StepResult::done();
                  })
            .key("go live", "Cmd+Shift+L")
            .frames("the sheet", 6)
            .step("confirm", confirmGoLive)
            .waitFor("Perform", [](Driver& d) { return d.workspace() == "perform"; }, "the show", 20.0)
            .frames("the show runs", 30)
            .click("leave", in(kPerform, "Leave Perform"))
            .step("answer the question", [](Driver& d) {
                return d.anyModal() ? d.click(in("###perform.rides", "Keep these values")) : StepResult::done("no question");
            })
            .waitFor("out of Perform", [](Driver& d) { return d.workspace() != "perform"; }, "the workspace", 10.0)
            .key("Cmd+S", "Cmd+S")
            .frames("it answers", 10)
            .check("it did not say to stop the show",
                   [](Driver& d) -> std::optional<std::string> {
                       return toasted(d, "Not saved: stop the show first, then save.")
                                  ? std::optional<std::string>("Cmd+S straight after the show said to stop the show first")
                                  : std::nullopt;
                   })
            .waitFor("the file on disk changed",
                     [](Driver& d) {
                         std::ifstream in(d.projectFile());
                         std::stringstream text;
                         text << in.rdbuf();
                         return text.str() != d.vars["fileBefore"];
                     },
                     "the saved file", 3.0)
            .cleanup("notifications", [](Driver& d) {
                d.store().clearNotifications();
                return d.workspace() == "perform" ? d.click(in(kPerform, "Leave Perform")) : StepResult::done();
            })
            .cleanup("stop the film", stopTransport)
            .take());
    // ADR-3359: the three places a person meets the live tempo and the clock device, captured to be looked at.
    out.push_back(
        T("perform.midi-sync-rows", "perform", "The tempo row and the clock device are where a person looks for them")
            .screen("Show setup, Perform, MIDI")
            .component("Tempo, Tap, Beat 1 now, Clock from")
            .expect("Show setup and Perform draw the tempo, Tap and Beat 1 now, and the MIDI panel's Devices page draws "
                    "the Clock from box; nothing is pressed that changes a setting")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .click("the Perform menu", byPartOfId(kProjectBar, "##perform-menu"))
            .frames("open", 4)
            .click("Show setup", in("##Popup_", "Show setup"))
            .frames("settle", 20)
            .check("Show setup has the row",
                   [](Driver& d) -> std::optional<std::string> {
                       return d.present(in("###setup.body", "Beat 1 now"))
                                  ? std::nullopt
                                  : std::optional<std::string>("no Beat 1 now in sight on Show setup");
                   })
            .capture("midi-sync-show-setup")
            .step("Advanced", [](Driver& d) { return goToWorkspace(d, "Advanced", "advanced"); })
            .step("View, MIDI", [](Driver& d) { return openMenuItem(d, "View", "MIDI"); })
            .frames("the panel opens", 20)
            .step("the Devices page", [](Driver& d) { return clickSwitch(d, "MIDI", "Devices"); })
            .frames("settle", 10)
            // A combo reports no label to the hooks, and this one is on a page of its own: the panel says where it drew it.
            .check("the Devices page has Clock from",
                   [](Driver& d) -> std::optional<std::string> {
                       const std::array<float, 2> size = d.clockFromSize();
                       return size[0] > 0.0f && size[1] > 0.0f
                                  ? std::nullopt
                                  : std::optional<std::string>("the Devices page drew no Clock from box");
                   })
            .capture("midi-sync-clock-device")
            .key("go live", "Cmd+Shift+L")
            .frames("the sheet", 6)
            .step("confirm", confirmGoLive)
            .waitFor("Perform", [](Driver& d) { return d.workspace() == "perform"; }, "the show", 20.0)
            .frames("settle", 20)
            .check("Perform has the row",
                   [](Driver& d) -> std::optional<std::string> {
                       return d.present(in(kPerform, "Beat 1 now"))
                                  ? std::nullopt
                                  : std::optional<std::string>("no Beat 1 now in sight in Perform");
                   })
            .capture("midi-sync-perform")
            .click("leave", in(kPerform, "Leave Perform"))
            .step("answer the question", [](Driver& d) {
                return d.anyModal() ? d.click(in("###perform.rides", "Keep these values")) : StepResult::done("no question");
            })
            .cleanup("leave the show", [](Driver& d) {
                return d.workspace() == "perform" ? d.click(in(kPerform, "Leave Perform")) : StepResult::done();
            })
            .cleanup("stop the film", stopTransport)
            .take());
    out.push_back(
        T("perform.shows-the-film", "perform", "A show draws the film's camera at the output's shape, and gives the viewpoint back")
            .screen("Perform")
            .component("camera, live picture")
            .expect("with the editor viewpoint moved away, going live draws the film's camera from the first picture, at "
                    "the project's output shape; leaving puts the viewpoint back where it was")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
            .step("on the film's camera", [](Driver& d) {
                d.setViewportMode("film");
                return StepResult::done();
            })
            .frames("settle", 20)
            .step("note the film", [](Driver& d) {
                keep(d, "film", d.drawnPose());
                d.setViewportMode("editor");
                return StepResult::done();
            })
            .frames("settle", 10)
            .step("point at the picture", [](Driver& d) {
                const auto c = d.canvasCentre();
                return d.moveTo(c[0], c[1]);
            })
            .step("back away", [](Driver& d) { return d.holdKey("S", 30); })
            .frames("settle", 20)
            .check("the editor viewpoint is elsewhere", [](Driver& d) -> std::optional<std::string> {
                keep(d, "editor", d.viewportPose());
                if (same(kept(d, "editor"), kept(d, "film"))) {
                    return std::string("holding S did not move the editor viewpoint");
                }
                return std::nullopt;
            })
            .key("go live", "Cmd+Shift+L")
            .frames("the sheet", 6)
            .step("confirm", confirmGoLive)
            .step("every picture is the film's", [](Driver& d) {
                if (d.workspace() != "perform") {
                    return StepResult::running("waiting for Perform");
                }
                if (d.worldUnwatched()) {
                    return StepResult::running("waiting for the show to be drawn");
                }
                if (!same(d.drawnPose(), kept(d, "film"))) {
                    return StepResult::fail(fmt::format("Output shows the camera at {}, the film's is at {}",
                                                        where(d.drawnPose()), where(kept(d, "film"))));
                }
                return StepResult::done();
            })
            .frames("settle", 40)
            .check("the film's camera", [](Driver& d) -> std::optional<std::string> {
                if (!same(d.drawnPose(), kept(d, "film"))) {
                    return fmt::format("the show draws the camera at {}, the film's is at {}", where(d.drawnPose()),
                                       where(kept(d, "film")));
                }
                return std::nullopt;
            })
            .check("the output's shape", [](Driver& d) -> std::optional<std::string> {
                return shapeOf(d.liveTarget(), d.outputFrame());
            })
            .capture("perform-output")
            .click("leave", in(kPerform, "Leave Perform"))
            .step("answer the question", [](Driver& d) {
                return d.anyModal() ? d.click(in("###perform.rides", "Keep these values")) : StepResult::done("no question");
            })
            .step("back in Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
            .frames("settle", 30)
            .check("the viewpoint is back where it was", [](Driver& d) -> std::optional<std::string> {
                if (d.viewportMode() != "editor") {
                    return fmt::format("the viewport now shows the \"{}\" view", d.viewportMode());
                }
                if (!same(d.viewportPose(), kept(d, "editor"))) {
                    return fmt::format("the editor viewpoint was at {} and is at {}", where(kept(d, "editor")),
                                       where(d.viewportPose()));
                }
                return std::nullopt;
            })
            .cleanup("leave the show", [](Driver& d) {
                return d.workspace() == "perform" ? d.click(in(kPerform, "Leave Perform")) : StepResult::done();
            })
            .cleanup("stop the film", stopTransport)
            .take());

    // ---- the projection from inside a show ------------------------------------------------------------------------
    const auto goLive = [](Driver& d) {
        if (d.workspace() == "perform") {
            return StepResult::done("already");
        }
        std::vector<StepFn> parts{[](Driver& x) { return x.key("Cmd+Shift+L"); }, [](Driver& x) { return x.wait(6); }};
        for (StepFn& part : confirmGoLiveParts()) {
            parts.push_back(std::move(part));
        }
        return d.seq(parts);
    };
    // The longest frame from just before the press until 30 frames after it, as the window opens or closes.
    const auto watchFrames = [](Driver& d) {
        d.resetWorstFrame();
        return StepResult::done();
    };
    const auto worstFrame = [](const std::string& what) {
        return [what](Driver& d) {
            d.note(fmt::format("longest frame {}: {:.1f} ms", what, d.worstFrameMs()));
            return StepResult::done(fmt::format("{:.1f} ms", d.worstFrameMs()));
        };
    };
    const auto leaveShow = [](Driver& d) {
        if (d.anyModal()) {
            return d.click(in("###perform.rides", "Keep these values"));
        }
        return d.workspace() == "perform" ? d.click(in(kPerform, "Leave Perform")) : StepResult::done();
    };
    const auto stillOn = [](Driver& d) -> std::optional<std::string> {
        if (d.workspace() != "perform" || !d.store().show.performanceMode) {
            return std::string("the show ended");
        }
        return std::nullopt;
    };

    // Leaving a show stops playback and returns the playhead to the start, by the button and by the held chord.
    const auto rides = [](Driver& d) {
        return d.anyModal() ? d.click(in("###perform.rides", "Keep these values")) : StepResult::done("no question");
    };
    const auto atTheStart = [](Driver& d) -> std::optional<std::string> {
        const Driver::TransportNow now = d.transportNow();
        if (now.playing) {
            return std::string("the playhead is still playing after the show was left");
        }
        return std::abs(now.position) < 1e-3
                   ? std::nullopt
                   : std::optional<std::string>(fmt::format("the playhead was left at {:.2f} s", now.position));
    };
    const auto stillPlaying = [](Driver& d) -> std::optional<std::string> {
        return d.transportNow().playing ? std::nullopt : std::optional<std::string>("going live stopped the playback");
    };
    out.push_back(
        T("perform.leaving-stops-and-rewinds", "perform", "Leaving Perform stops the playback and returns to the start")
            .screen("Perform")
            .component("Leave Perform, the held chord, the transport")
            .expect("with the film playing, going live leaves it playing; Leave Perform stops it and returns to the start, "
                    "and so does holding the leave chord")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("go to Inspect", [](Driver& d) { return goToWorkspace(d, "Inspect", "inspect"); })
            .key("play", "Space")
            .waitFor("playing", [](Driver& d) { return d.transportNow().playing; }, "playback", 5.0)
            .step("go live", goLive)
            .frames("the show runs", 60)
            .check("still playing in the show", stillPlaying)
            .step("time the leaving", watchFrames)
            .click("leave", in(kPerform, "Leave Perform"))
            .step("answer the question", rides)
            .waitFor("out of Perform", [](Driver& d) { return d.workspace() != "perform"; }, "the workspace", 10.0)
            .frames("settle", 30)
            .step("the leaving", worstFrame("leaving the show"))
            .check("stopped at the start", atTheStart)
            .key("play again", "Space")
            .waitFor("playing again", [](Driver& d) { return d.transportNow().playing; }, "playback", 5.0)
            .step("go live again", goLive)
            .frames("the show runs", 60)
            .check("still playing in the second show", stillPlaying)
            .step("hold the leave chord", [](Driver& d) { return d.holdKey("Cmd+Shift+L", 150); })
            .step("answer the question", rides)
            .waitFor("out of Perform again", [](Driver& d) { return d.workspace() != "perform"; }, "the workspace", 10.0)
            .frames("settle", 30)
            .check("stopped at the start", atTheStart)
            .cleanup("leave the show", [](Driver& d) {
                return d.workspace() == "perform" ? d.click(in(kPerform, "Leave Perform")) : StepResult::done();
            })
            .cleanup("stop the film", stopTransport)
            .take());
    out.push_back(
        T("perform.projection", "perform", "The projection starts and stops from inside a show, and the show goes on")
            .screen("Perform")
            .component("Start projection")
            .expect("Start opens the projection Show setup opens; one tap on Stop closes the "
                    "window; the show stays on, the camera is the film's and the picture keeps the output's shape; Show setup "
                    "shows the same state; holding the leave chord works from the projection window")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("one screen, windowed", [](Driver& d) {
                d.chooseWindowedProjection();
                return StepResult::done();
            })
            .step("go live", goLive)
            .waitFor("in Perform with the show drawn", [](Driver& d) { return d.workspace() == "perform" && !d.worldUnwatched(); },
                     "the show")
            .frames("settle", 20)
            .step("note the frames drawn", [](Driver& d) {
                d.setNum("drawn", static_cast<double>(d.worldFramesDrawn()));
                return StepResult::done();
            })
            .frames("run", 10)
            .check("drawn with nothing shown it", [](Driver& d) -> std::optional<std::string> {
                return static_cast<double>(d.worldFramesDrawn()) > d.num("drawn") ? std::nullopt
                    : std::optional<std::string>("the show is not being drawn without a projection");
            })
            .step("note the camera", [](Driver& d) {
                keep(d, "show", d.drawnPose());
                return StepResult::done();
            })
            .step("time the opening", watchFrames)
            .click("Start projection", in(kPerform, "Start projection"))
            .frames("open", 30)
            .step("the opening", worstFrame("opening the projection"))
            .waitFor("the projection is open", [](Driver& d) { return d.projecting(); }, "the projection")
            .check("the show is still on", stillOn)
            .check("the same camera", [](Driver& d) -> std::optional<std::string> {
                return same(d.drawnPose(), kept(d, "show")) ? std::nullopt
                                                           : std::optional<std::string>("the camera changed");
            })
            .check("the projection is given its window's pixels", [](Driver& d) -> std::optional<std::string> {
                const auto target = d.liveTarget();
                return target[0] >= 640 ? shapeOf(target, {640, 360})
                                        : std::optional<std::string>(fmt::format("{}x{}", target[0], target[1]));
            })
            .capture("perform-projecting")
            .step("time the closing", watchFrames)
            .click("tap Stop", in(kPerform, "Stop projection"))
            .frames("closed", 10)
            .check("one tap stopped it", [](Driver& d) -> std::optional<std::string> {
                return d.projecting() ? std::optional<std::string>("a click on Stop left the projection open") : std::nullopt;
            })
            .frames("after", 20)
            .step("the closing", worstFrame("closing the projection"))
            .check("the show is still on", stillOn)
            .check("the show is drawn at the output's shape again", [](Driver& d) -> std::optional<std::string> {
                return d.worldUnwatched() ? std::optional<std::string>("the show is not being drawn")
                                          : shapeOf(d.liveTarget(), d.outputFrame());
            })
            .check("the same camera", [](Driver& d) -> std::optional<std::string> {
                return same(d.drawnPose(), kept(d, "show")) ? std::nullopt
                                                           : std::optional<std::string>("the camera changed");
            })
            .click("Start again", in(kPerform, "Start projection"))
            .frames("open", 30)
            .step("hold the leave chord in the projection window",
                  [](Driver& d) { return d.holdKeyInProjection("Cmd+Shift+L", 150); })
            .frames("settle", 20)
            .check("the show was left", [](Driver& d) -> std::optional<std::string> {
                return d.workspace() == "perform" ? std::optional<std::string>("still in Perform") : std::nullopt;
            })
            .step("answer the question", [](Driver& d) {
                return d.anyModal() ? d.click(in("###perform.rides", "Keep these values")) : StepResult::done("no question");
            })
            .check("still projecting", [](Driver& d) -> std::optional<std::string> {
                return d.projecting() ? std::nullopt : std::optional<std::string>("leaving closed the projection");
            })
            // Outside the show with the projection open: Show setup is still the way in, and Stop is in plain sight,
            // where Start was. What a show blocks on that page stays blocked.
            .click("the Perform menu", byPartOfId(kProjectBar, "##perform-menu"))
            .frames("open", 4)
            .check("Show setup is offered while projecting", [](Driver& d) -> std::optional<std::string> {
                const Item* item = d.find(in("##Popup_", "Show setup"));
                if (item == nullptr || item->disabled) {
                    return std::string("Show setup is grayed out while a projection is running");
                }
                return std::nullopt;
            })
            .click("Show setup", in("##Popup_", "Show setup"))
            .frames("settle", 20)
            .check("Stop is in plain sight", [](Driver& d) -> std::optional<std::string> {
                const Item* stop = d.find(in("###setup.body", "Stop projection"));
                if (stop == nullptr) {
                    return std::string("no Stop projection in sight on Show setup");
                }
                d.setNum("stopX", stop->rect.x0);
                d.setNum("stopY", stop->rect.y0);
                return std::nullopt;
            })
            .check("the set list stays closed to a show", [](Driver& d) -> std::optional<std::string> {
                const Item* add = d.find(in("###setup.body", "Add the open project"));
                return add != nullptr && add->disabled
                           ? std::nullopt
                           : std::optional<std::string>("the set list can be changed during a show");
            })
            .capture("show-setup-projecting")
            .click("stop it from Show setup", in("###setup.body", "Stop projection"))
            .frames("closed", 20)
            .check("Start is where Stop was", [](Driver& d) -> std::optional<std::string> {
                if (d.projecting()) {
                    return std::string("Stop projection left the projection open");
                }
                const Item* start = d.find(in("###setup.body", "Start projection"));
                if (start == nullptr) {
                    return std::string("no Start projection in sight");
                }
                if (std::abs(start->rect.x0 - d.num("stopX")) > 1.0 || std::abs(start->rect.y0 - d.num("stopY")) > 1.0) {
                    return fmt::format("Stop was at ({:.0f}, {:.0f}), Start is at ({:.0f}, {:.0f})", d.num("stopX"),
                                       d.num("stopY"), start->rect.x0, start->rect.y0);
                }
                return std::nullopt;
            })
            .click("start it from Show setup", in("###setup.body", "Start projection"))
            .frames("open", 30)
            .check("Show setup says it is running", [](Driver& d) -> std::optional<std::string> {
                return d.projecting() && d.present(in("###setup.body", "Stop projection"))
                           ? std::nullopt
                           : std::optional<std::string>("Show setup does not show a running projection");
            })
            .step("go live with it open", goLive)
            .waitFor("in Perform", [](Driver& d) { return d.workspace() == "perform"; }, "Perform")
            .frames("settle", 20)
            .check("Perform offers Stop", [](Driver& d) -> std::optional<std::string> {
                return d.present(in(kPerform, "Stop projection"))
                           ? std::nullopt
                           : std::optional<std::string>("Perform does not show the projection Show setup started");
            })
            .click("stop it there", in(kPerform, "Stop projection"))
            .frames("closed", 10)
            .check("stopped", [](Driver& d) -> std::optional<std::string> {
                return d.projecting() ? std::optional<std::string>("still projecting") : std::nullopt;
            })
            .check("the show is still on", stillOn)
            .cleanup("stop and leave", [](Driver& d) {
                if (d.workspace() == "perform") {
                    return d.click(in(kPerform, "Leave Perform"));
                }
                return StepResult::done();
            })
            .cleanup("stop the film", stopTransport)
            .take());
    // ADR-3444: the projection Show setup starts is a show for a project with no song. The input is the benchmark's
    // synthetic one: no microphone or device is opened.
    out.push_back(
        T("perform.projection-opens-live-input", "perform",
          "Start projection from Show setup opens a songless project's saved input, and Stop closes it")
            .screen("Show setup")
            .component("Start projection, Stop projection")
            .expect("with no song and a saved audio input, Start projection opens it and runs the transport; Stop "
                    "projection closes it and stops")
            .tag("real-input")
            .step("project", needProject, 20.0)
            .step("no song, a saved input, one screen",
                  [](Driver& d) {
                      if (auto r = d.engine()->setAudioClips({}); !r) {
                          return StepResult::fail(r.error().message);
                      }
                      d.setSavedAudioInput("synthetic:2");
                      d.chooseWindowedProjection();
                      return StepResult::done();
                  })
            .click("the Perform menu", byPartOfId(kProjectBar, "##perform-menu"))
            .frames("open", 4)
            .click("Show setup", in("##Popup_", "Show setup"))
            .frames("settle", 20)
            .check("nothing is open yet",
                   [](Driver& d) -> std::optional<std::string> {
                       return d.engine()->hasLiveInput() ? std::optional<std::string>("an input is already open")
                                                         : std::nullopt;
                   })
            .click("Start projection", in("###setup.body", "Start projection"))
            .frames("open", 30)
            .check("the saved input is open and the transport runs",
                   [](Driver& d) -> std::optional<std::string> {
                       if (!d.projecting() || !d.engine()->hasLiveInput() || !d.transportNow().playing) {
                           return fmt::format("projecting {}, input {}, playing {}", d.projecting(),
                                              d.engine()->hasLiveInput(), d.transportNow().playing);
                       }
                       return std::nullopt;
                   })
            .click("Stop projection", in("###setup.body", "Stop projection"))
            .frames("closed", 20)
            .check("closed and stopped",
                   [](Driver& d) -> std::optional<std::string> {
                       if (d.projecting() || d.engine()->hasLiveInput() || d.transportNow().playing) {
                           return fmt::format("projecting {}, input {}, playing {}", d.projecting(),
                                              d.engine()->hasLiveInput(), d.transportNow().playing);
                       }
                       return std::nullopt;
                   })
            .cleanup("stop projecting",
                     [](Driver& d) {
                         return d.projecting() ? d.click(in("###setup.body", "Stop projection")) : StepResult::done();
                     })
            .cleanup("the input and the song back",
                     [](Driver& d) {
                         d.closeSyntheticInput();
                         const std::filesystem::path at = d.engine()->projectPath();
                         if (auto r = d.engine()->loadProject(at); !r) {
                             return StepResult::fail(r.error().message);
                         }
                         return StepResult::done();
                     })
            .take());
    {
        // ADR-3360: a rehearsal must not make Studio drop frames. Opt-in and on a heavy project: the numbers mean
        // nothing on the fixture, and the job takes a second copy of the project.
        T t("perf.rehearsal-frames", "perf", "Studio's frames while a rehearsal job runs");
        // The limits (ui/e2e/e2e_logic.hpp) come from runs with an empty pipeline cache: tighten them after the first warm one.
        // The line for the report, and what is over the limits in it (empty: within them).
        const auto line = [](Driver& d, const std::string& what, const ui::e2e::FrameLimits& limits) {
            const std::string said = fmt::format("{}: {} frames, worst {:.1f} ms, {} over 33 ms", what, d.timedFrames(),
                                                 d.worstFrameMs(), d.longFrames());
            d.note(said);
            log::info("studio-e2e: rehearsal-frames: {}", said);
            const std::string over = ui::e2e::judgeFrames(
                {.frames = d.timedFrames(), .worstMs = d.worstFrameMs(), .over33 = d.longFrames()}, limits);
            return over.empty() ? over : fmt::format("{}: {}", what, over);
        };
        t.screen("Create")
            .component("rehearsal.run, the frame loop")
            .expect("Studio's frames stay within the limits left alone, and while a rehearsal job runs")
            .step("asked for, with a project",
                  [](Driver& d) {
                      if (std::getenv("AVGEN_E2E_REHEARSAL_PERF") == nullptr) {
                          return StepResult::skip("set AVGEN_E2E_REHEARSAL_PERF=1 and run with a heavy --project");
                      }
                      return needProject(d);
                  })
            .waitFor("the project has opened", [](Driver& d) { return !d.opening(); }, "the project", 90.0)
            .step("live, with 24 keys",
                  [](Driver& d) {
                      std::string error;
                      const auto call = [&](const char* tool, const nlohmann::json& args) {
                          if (error.empty()) {
                              static_cast<void>(d.callTool(tool, args, &error));
                          }
                      };
                      call("project.set_live_mode", {{"live", true}});
                      call("signal.create_source",
                           {{"kind", "macro"},
                            {"name", "rehearsed"},
                            {"settings", {{"knobs", {{{"name", "rehearsedKnob"}, {"default", 0.0}}}}}}});
                      call("midi.add_mapping", {{"kind", "note"},
                                                {"number", 60},
                                                {"numberHigh", 83},
                                                {"parameter", "macros/rehearsedKnob"}});
                      call("modulation.create", {{"source", "macro.rehearsedKnob"},
                                                 {"target", "camera/lens/focalLength"},
                                                 {"amount", 4.0}});
                      return error.empty() ? StepResult::done() : StepResult::fail(error);
                  })
            .frames("settled", 180)
            .step("start the baseline", [](Driver& d) {
                d.resetWorstFrame();
                return StepResult::done();
            })
            .step("baseline",
                  [line](Driver& d) {
                      if (d.timedFrames() < 600) {
                          return StepResult::running("600 frames");
                      }
                      const std::string over = line(d, "baseline", ui::e2e::kRehearsalBaseline);
                      return over.empty() ? StepResult::done() : StepResult::fail(over);
                  },
                  60.0)
            .step("start a rehearsal",
                  [](Driver& d) {
                      std::string error;
                      d.resetWorstFrame();
                      const nlohmann::json r = d.callAssistantTool("rehearsal.run", {{"sweep", true}}, &error);
                      if (!error.empty()) {
                          return StepResult::fail(error);
                      }
                      d.vars["job"] = r.value("job", std::string{});
                      d.vars["since"] = std::to_string(std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count());
                      return StepResult::done();
                  })
            .step("while it runs",
                  [line](Driver& d) {
                      std::string error;
                      const nlohmann::json r = d.callAssistantTool("job.status", {{"id", d.vars["job"]}}, &error);
                      const std::string state = r.is_object() ? r.value("state", std::string{}) : std::string{};
                      const double seconds =
                          std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() -
                          std::stod(d.vars["since"]);
                      const bool over = state == "succeeded" || state == "failed" || state == "cancelled";
                      // A job that outlasts the test still leaves its numbers: the frames are what is read here.
                      if (error.empty() && !over && seconds < 80.0) {
                          return StepResult::running("the job");
                      }
                      const std::string phase = r.is_object() ? r.value("phase", std::string{}) : std::string{};
                      const std::string slow = line(
                          d, fmt::format("during the rehearsal ({} after {:.0f} s, {})", state, seconds, phase),
                          ui::e2e::kRehearsalWhileRendering);
                      if (!error.empty() || state == "failed" || state == "cancelled") {
                          return StepResult::fail(error.empty() ? r.dump() : error);
                      }
                      if (!over) {
                          static_cast<void>(d.callAssistantTool("job.cancel", {{"id", d.vars["job"]}}, &error));
                          return slow.empty() ? StepResult::done() : StepResult::fail(slow);
                      }
                      const nlohmann::json report =
                          r.value("result", nlohmann::json::object()).value("rehearsal", nlohmann::json::object());
                      for (const char* key : {"partial", "notDrawn"}) {
                          if (report.contains(key)) {
                              log::info("studio-e2e: rehearsal-frames: {}: {}", key, report.at(key).dump());
                          }
                      }
                      return slow.empty() ? StepResult::done() : StepResult::fail(slow);
                  },
                  100.0);
        out.push_back(t.take());
    }

}

} // namespace avgen::app::e2e
