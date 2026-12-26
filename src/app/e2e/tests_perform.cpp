// Studio E2E: a show (ADR-3343). The editor's viewpoint is moved by hand, the show is started with the keys a person
// uses, and the frame drawn, its size and the picture under the monitor are checked; leaving puts the viewpoint back.

#include "app/e2e/tests_common.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>

namespace avgen::app::e2e {

namespace {

constexpr const char* kCanvas = "###inspect.canvas";
constexpr const char* kGoLive = "###perform.golive";
constexpr const char* kPerform = "###perform.body";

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

} // namespace

void addPerformTests(std::vector<TestDef>& out) {
    out.push_back(
        T("perform.shows-the-film", "perform", "A show draws the film's camera at the output's shape, and gives the viewpoint back")
            .screen("Perform")
            .component("camera, Output picture")
            .expect("with the editor viewpoint moved away, going live draws the film's camera from the first picture, at "
                    "the project's output shape, sharp at the size shown; leaving puts the viewpoint back where it was")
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
            .step("confirm", [](Driver& d) {
                if (d.workspace() == "perform") {
                    return StepResult::done("no sheet");
                }
                return d.click(in(kGoLive, "Go Live"));
            })
            .step("every picture is the film's", [](Driver& d) {
                if (d.workspace() != "perform") {
                    return StepResult::running("waiting for Perform");
                }
                if (!d.outputPicture().shown) {
                    return StepResult::running("waiting for the Output picture");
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
            .check("the output's shape, sharp", [](Driver& d) -> std::optional<std::string> {
                const auto p = d.outputPicture();
                const auto frame = d.outputFrame();
                if (!p.shown) {
                    return std::string("no Output picture");
                }
                const double aspect = static_cast<double>(p.width) / p.height;
                const double wanted = static_cast<double>(frame[0]) / frame[1];
                if (std::abs(aspect - wanted) > 0.01) {
                    return fmt::format("the picture is {}x{}; the output frame is {}x{}", p.width, p.height, frame[0],
                                       frame[1]);
                }
                const double need = std::min(static_cast<double>(p.pixelsWide), static_cast<double>(frame[0]));
                if (static_cast<double>(p.width) < need - 4.0) {
                    return fmt::format("{} pixels of picture are stretched over {:.0f} on screen", p.width, p.pixelsWide);
                }
                return std::nullopt;
            })
            .capture("perform-output")
            .click("leave", in(kPerform, "Leave Perform"))
            .step("answer the question", [](Driver& d) {
                return d.anyModal() ? d.click(in("###perform.rides", "Keep These Values")) : StepResult::done("no question");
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
            .take());
}

} // namespace avgen::app::e2e
