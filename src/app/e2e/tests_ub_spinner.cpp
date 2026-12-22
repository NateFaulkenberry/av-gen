// Studio E2E: the spinner of a running iteration turns (the thread's "Iteration N  Working" line).

#include "app/e2e/tests_common.hpp"
#include "app/e2e/tests_ub.hpp"

#include "ui/kit/widgets.hpp"

#include <cmath>
#include <imgui.h>
#include <fmt/format.h>

namespace avgen::app::e2e {
using namespace ub;

void addUiBatchSpinnerTests(std::vector<TestDef>& out) {
    out.push_back(
        T("regress.spinner-turns", "regress", "the spinner on a running iteration's line turns from frame to frame")
            .screen("Create > Conversation")
            .component("thread section line, busy glyph")
            .expect("while an iteration runs, the busy glyph is drawn at a different angle on later frames, and Studio keeps "
                    "drawing frames while it does")
            .tag("real-input")
            .tag("regress")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("count the glyphs drawn so far", [](Driver& d) { d.setNum("_n_start", static_cast<double>(ui::kit::busyDrawCount())); return StepResult::done(); })
            .type("the message", byId("###create.thread", "##message"), "SPIN-ITER look at the timeline")
            .click("Send", exactly("###create.thread", "Send"))
            .waitFor("a running iteration shows its spinner",
                     [](Driver& d) {
                         return d.create() != nullptr && d.create()->model().composerFacts(false).taskRunning &&
                                static_cast<double>(ui::kit::busyDrawCount()) > d.num("_n_start");
                     },
                     "the busy glyph drawn while the turn runs", 20.0)
            .step("sample the angle",
                  [](Driver& d) {
                      d.setNum("_a0", ui::kit::busyAngle());
                      d.setNum("_n0", static_cast<double>(ui::kit::busyDrawCount()));
                      d.setNum("_changes", 0.0);
                      return StepResult::done();
                  })
            .frames("some frames", 7)
            .step("sample again",
                  [](Driver& d) {
                      const double a = ui::kit::busyAngle();
                      d.setNum("_changes", d.num("_changes") + (std::abs(a - d.num("_a0")) > 1e-3 ? 1.0 : 0.0));
                      d.setNum("_a1", a);
                      d.vars["log"] = fmt::format("a0={} a1={} frame={} time={:.3f} draws={}", d.num("_a0"), a, ImGui::GetFrameCount(), ImGui::GetTime(), ui::kit::busyDrawCount());
                      return StepResult::done();
                  })
            .frames("some frames", 11)
            .step("and again",
                  [](Driver& d) {
                      const double a = ui::kit::busyAngle();
                      d.setNum("_changes", d.num("_changes") + (std::abs(a - d.num("_a1")) > 1e-3 ? 1.0 : 0.0));
                      return StepResult::done();
                  })
            .check("the angle changed between frames, and the glyph was drawn on each of them",
                   [](Driver& d) -> std::optional<std::string> {
                       if (d.num("_changes") < 2.0) {
                           return fmt::format("the busy glyph's angle changed {} of 2 times across the frames ({}, then {})", d.num("_changes"), d.vars["log"], ui::kit::busyAngle());
                       }
                       if (static_cast<double>(ui::kit::busyDrawCount()) - d.num("_n0") < 10.0) {
                           return std::string("the glyph was drawn on fewer than 10 of the next 18 frames");
                       }
                       return std::nullopt;
                   })
            .waitFor("the turn ends", [](Driver& d) { return !d.create()->model().composerFacts(false).taskRunning; },
                     "the iteration to finish", 30.0)
            .cleanup("click the message box", [](Driver& d) { return d.click(byId("###create.thread", "##message")); })
            .cleanup("select all", [](Driver& d) { return d.key("Cmd+A"); })
            .cleanup("delete", [](Driver& d) { return d.key("Backspace"); })
            .cleanup("let go of the keyboard", [](Driver& d) { return d.key("Escape"); })
            .take());

    out.push_back(
        T("regress.details-chip-turns", "regress", "the Working chip in Details turns its glyph and keeps its text off the border")
            .screen("Create > Details")
            .component("details status chip, busy glyph")
            .expect("while an iteration runs, the Details panel's status chip draws the busy glyph at a different angle on "
                    "later frames, and the glyph and text sit inside the chip's border with room to spare")
            .tag("real-input")
            .tag("regress")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .type("the message", byId("###create.thread", "##message"), "SPIN-ITER look at the timeline")
            .click("Send", exactly("###create.thread", "Send"))
            .waitFor("a running iteration", [](Driver& d) { return d.create() != nullptr && d.create()->model().composerFacts(false).taskRunning; },
                     "the turn to run", 20.0)
            .step("open Details", [](Driver& d) {
                d.create()->openDetails();
                return StepResult::done();
            })
            .waitFor("the chip shows the busy glyph",
                     [](Driver& d) {
                         const auto c = ui::kit::chipDrawn("details-state");
                         return c.busy && c.draws > 0;
                     },
                     "the Working chip drawn with the busy glyph", 10.0)
            .step("sample the angle",
                  [](Driver& d) {
                      d.setNum("_c0", ui::kit::chipDrawn("details-state").glyphAngle);
                      d.setNum("_changes", 0.0);
                      return StepResult::done();
                  })
            .frames("some frames", 7)
            .step("sample again",
                  [](Driver& d) {
                      const auto c = ui::kit::chipDrawn("details-state");
                      d.setNum("_changes", d.num("_changes") + (std::abs(c.glyphAngle - d.num("_c0")) > 1e-3 ? 1.0 : 0.0));
                      d.setNum("_c1", c.glyphAngle);
                      return StepResult::done();
                  })
            .frames("some frames", 11)
            .step("and again",
                  [](Driver& d) {
                      const auto c = ui::kit::chipDrawn("details-state");
                      d.setNum("_changes", d.num("_changes") + (std::abs(c.glyphAngle - d.num("_c1")) > 1e-3 ? 1.0 : 0.0));
                      return StepResult::done();
                  })
            .check("the chip's glyph turned between frames",
                   [](Driver& d) -> std::optional<std::string> {
                       if (d.num("_changes") < 2.0) {
                           return fmt::format("the Details chip's glyph angle changed {} of 2 times", d.num("_changes"));
                       }
                       return std::nullopt;
                   })
            .check("the chip has room around its glyph and text",
                   [](Driver& d) -> std::optional<std::string> {
                       const auto c = ui::kit::chipDrawn("details-state");
                       const float left = c.contentMin.x - c.boxMin.x;
                       const float right = c.boxMax.x - c.contentMax.x;
                       const float top = c.contentMin.y - c.boxMin.y;
                       const float bottom = c.boxMax.y - c.contentMax.y;
                       if (left < 8.0f || right < 8.0f || top < 3.0f || bottom < 3.0f) {
                           return fmt::format("the chip's padding is left {:.1f}, right {:.1f}, top {:.1f}, bottom {:.1f} px (want 8, 8, 3, 3 at least)",
                                              left, right, top, bottom);
                       }
                       return std::nullopt;
                   })
            .waitFor("the turn ends", [](Driver& d) { return !d.create()->model().composerFacts(false).taskRunning; },
                     "the iteration to finish", 30.0)
            .cleanup("close Details", [](Driver& d) {
                if (d.create() != nullptr) {
                    d.create()->closeDetails();
                }
                return StepResult::done();
            })
            .cleanup("click the message box", [](Driver& d) { return d.click(byId("###create.thread", "##message")); })
            .cleanup("select all", [](Driver& d) { return d.key("Cmd+A"); })
            .cleanup("delete", [](Driver& d) { return d.key("Backspace"); })
            .cleanup("let go of the keyboard", [](Driver& d) { return d.key("Escape"); })
            .take());

}

} // namespace avgen::app::e2e
