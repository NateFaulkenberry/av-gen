// Studio E2E: a note's "Go to frame" and "Go to time" show the note's clip in the viewer when another result is shown, and leave
// it paused on the note's frame.

#include "app/e2e/tests_common.hpp"
#include "app/e2e/tests_ub.hpp"

#include <fmt/format.h>

namespace avgen::app::e2e {
using namespace ub;

namespace {

bool shows(Driver& d, const std::string& clip, std::uint64_t frame) {
    auto* c = d.create()->viewer().clip();
    return d.create()->viewer().state().a == jobOf(d, clip) && c != nullptr && c->frames() == 12 && c->settled() &&
           c->frame() == frame && !c->playing();
}

} // namespace

void addUiBatchGotoTests(std::vector<TestDef>& out) {
    out.push_back(
        T("regress.note-go-to-clip", "regress", "Go to frame and Go to time show the note's clip, paused on its frame")
            .screen("Create > Results viewer, Notes")
            .component("notes list, result viewer, clip player")
            .expect("with a pin on one clip's frame 2 and a time note on its frame 6, and another clip shown and playing, "
                    "Go to frame makes the first clip A, paused on frame 2; Go to time does the same on frame 6")
            .tag("real-input")
            .tag("regress")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("render the first clip", [](Driver& d) { return renderClip(d, "renders/e2e-g1.mov"); }, 60.0)
            .step("render the second clip", [](Driver& d) { return renderClip(d, "renders/e2e-g2.mov"); }, 60.0)
            .waitFor("both cards are listed", [](Driver& d) { return d.create() != nullptr && cardOf(d, "e2e-g1.mov") >= 0 && cardOf(d, "e2e-g2.mov") >= 0; },
                     "both clips' cards (the rail is listed again within 15 s)", 90.0)
            .step("click the first clip's card", [](Driver& d) { return clickCard(d, jobOf(d, "e2e-g1.mov")); })
            .waitFor("the first clip is shown",
                     [](Driver& d) {
                         auto* c = d.create()->viewer().clip();
                         return d.create()->viewer().state().a == jobOf(d, "e2e-g1.mov") && c != nullptr && c->frames() == 12 && c->settled();
                     },
                     "the first clip loaded", 30.0)
            .step("show the clip alone", aloneStep)
            .step("seek to frame 2", [](Driver& d) { d.create()->viewer().clip()->seek(2); return StepResult::done(); })
            .waitFor("frame 2", [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && c->settled() && c->frame() == 2; }, "frame 2", 10.0)
            .step("Space + click pins a note",
                  [](Driver& d) {
                      const auto& panes = d.create()->viewer().panes();
                      if (panes.empty() || !panes.front().ready) {
                          return StepResult::fail("no picture");
                      }
                      const auto& im = panes.front().image;
                      return d.dragHeld("Space", im.x + im.w * 0.4f, im.y + im.h * 0.5f, im.x + im.w * 0.4f, im.y + im.h * 0.5f, 0);
                  })
            .frames("let the field open", 6)
            .step("type the words", [](Driver& d) { return d.create()->notes().composing() ? d.typeText("the pin") : StepResult::fail("no field"); })
            .key("Enter adds it", "Enter")
            .frames("settle", 6)
            .step("make sure the first clip is still shown",
                  [](Driver& d) {
                      if (d.phase() == 0 && d.create()->viewer().state().a == jobOf(d, "e2e-g1.mov")) {
                          return StepResult::done();
                      }
                      return clickCard(d, jobOf(d, "e2e-g1.mov"));
                  })
            .waitFor("it is loaded",
                     [](Driver& d) {
                         auto* c = d.create()->viewer().clip();
                         return d.create()->viewer().state().a == jobOf(d, "e2e-g1.mov") && c != nullptr && c->frames() == 12 && c->settled();
                     },
                     "the first clip shown and loaded", 30.0)
            .step("seek to frame 6", [](Driver& d) { d.create()->viewer().clip()->seek(6); return StepResult::done(); })
            .waitFor("frame 6", [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && c->settled() && c->frame() == 6; }, "frame 6", 10.0)
            .click("Time note, in the transport row", exactly(kResults, "Time note"))
            .frames("let the field open", 6)
            .step("type the words", [](Driver& d) { return d.create()->notes().composing() ? d.typeText("the time") : StepResult::fail("no field"); })
            .key("Enter adds it", "Enter")
            .frames("settle", 6)
            .step("click the second clip's card", [](Driver& d) { return clickCard(d, jobOf(d, "e2e-g2.mov")); })
            .waitFor("the second clip is shown",
                     [](Driver& d) { auto* c = d.create()->viewer().clip(); return d.create()->viewer().state().a == jobOf(d, "e2e-g2.mov") && c != nullptr && c->settled(); },
                     "the second clip shown", 20.0)
            .waitFor("the second clip is loaded",
                     [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && c->frames() == 12 && c->settled(); }, "loaded", 20.0)
            .click("play it", byId(kResults, "##clip-play"))
            .waitFor("it plays", [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && c->playing(); }, "playing", 10.0)
            .click("Go to frame", exactly("###create.thread", "Go to frame"))
            .waitFor("the first clip, paused on frame 2", [](Driver& d) { return shows(d, "e2e-g1.mov", 2); },
                     "the pin's clip shown and paused on its frame", 20.0)
            .step("click the second clip's card", [](Driver& d) { return clickCard(d, jobOf(d, "e2e-g2.mov")); })
            .waitFor("the second clip is shown again",
                     [](Driver& d) { return d.create()->viewer().state().a == jobOf(d, "e2e-g2.mov"); }, "the second clip shown", 20.0)
            .waitFor("the second clip is loaded",
                     [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && c->frames() == 12 && c->settled(); }, "loaded", 20.0)
            .click("play it", byId(kResults, "##clip-play"))
            .waitFor("it plays", [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && c->playing(); }, "playing", 10.0)
            .click("Go to time", exactly("###create.thread", "Go to time"))
            .waitFor("the first clip, paused on frame 6", [](Driver& d) { return shows(d, "e2e-g1.mov", 6); },
                     "the time note's clip shown and paused on its frame", 20.0)
            .cleanup("put the viewer's mode back", restoreModeStep)
            .cleanup("pause", [](Driver& d) {
                if (auto* c = d.create()->viewer().clip(); c != nullptr && c->playing()) {
                    c->pause();
                }
                return StepResult::done();
            })
            .cleanup("remove its notes", [](Driver& d) { removeNotesOn(d, {"e2e-g1.mov", "e2e-g2.mov"}); return StepResult::done(); })
            .cleanup("remove the clips", [](Driver& d) { removeRenders(d, {"e2e-g1.mov", "e2e-g2.mov"}); return StepResult::done(); })
            .take());
}

} // namespace avgen::app::e2e
