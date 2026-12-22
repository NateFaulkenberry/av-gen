// Studio E2E: the December UI batch (a clip's note does not hold the viewer, the thread's tool errors, the clip transport's
// room, the spinner, sent notes). Real input throughout.

#include "app/e2e/tests_common.hpp"
#include "app/e2e/tests_ub.hpp"

#include "app/application.hpp"
#include "ui/workspace/create_workspace.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <nlohmann/json.hpp>

#include <filesystem>

namespace avgen::app::e2e {
using namespace ub;

void addUiBatchTests(std::vector<TestDef>& out) {
    // A note made on a clip's frame does not hold the viewer: a result clicked afterwards is shown, and the note stays.
    out.push_back(
        T("regress.note-does-not-hold-viewer", "regress", "a clip with a timed note, then a new clip: clicking the new clip's card shows and plays it")
            .screen("Create > Results viewer")
            .component("result viewer, notes, result card")
            .expect("after a note is pinned on the first clip's frame, a second clip is rendered (as numbered images, the way an agent renders one to look at); clicking its card makes it the "
                    "viewer's A and it plays; the first clip's note is still saved on the first clip")
            .tag("real-input")
            .tag("regress")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .step("render the first clip", [](Driver& d) { return renderClip(d, "renders/e2e-n1.mp4"); }, 60.0)
            .waitFor("its card is listed", [](Driver& d) { return d.create() != nullptr && cardOf(d, "e2e-n1.mp4") >= 0; },
                     "the first clip's card (the rail is listed again within 15 s)", 90.0)
            .step("click the first clip's card",
                  [](Driver& d) { return d.click(withIndex(byId(kResults, "##card"), cardOf(d, "e2e-n1.mp4"))); })
            .waitFor("the first clip is shown",
                     [](Driver& d) {
                         auto* c = d.create()->viewer().clip();
                         return d.create()->viewer().state().a == jobOf(d, "e2e-n1.mp4") && c != nullptr && c->frames() == 12 && c->settled();
                     },
                     "the first clip loaded", 30.0)
            .step("seek to frame 2", [](Driver& d) { d.create()->viewer().clip()->seek(2); return StepResult::done(); })
            .waitFor("frame 2",
                     [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && c->settled() && c->frame() == 2; },
                     "the playhead on frame 2", 10.0)
            .step("Space + click pins a note on the frame",
                  [](Driver& d) {
                      const auto& panes = d.create()->viewer().panes();
                      if (panes.empty() || !panes.front().ready) {
                          return StepResult::fail("no picture");
                      }
                      const auto& im = panes.front().image;
                      return d.dragHeld("Space", im.x + im.w * 0.4f, im.y + im.h * 0.5f, im.x + im.w * 0.4f, im.y + im.h * 0.5f, 0);
                  })
            .frames("let the field open", 6)
            .step("type the words",
                  [](Driver& d) { return d.create()->notes().composing() ? d.typeText("flicker here") : StepResult::fail("no note field opened"); })
            .key("Enter adds it", "Enter")
            .frames("settle", 6)
            .step("render the second clip", [](Driver& d) { return renderSequence(d, "e2e-n2"); }, 60.0)
            .waitFor("its card is listed", [](Driver& d) { return cardOf(d, "e2e-n2/frame_000000.png") >= 0; },
                     "the second clip's card", 90.0)
            .step("click the second clip's card",
                  [](Driver& d) { return d.click(withIndex(byId(kResults, "##card"), cardOf(d, "e2e-n2/frame_000000.png"))); })
            .waitFor("the second clip is shown",
                     [](Driver& d) {
                         auto* c = d.create()->viewer().clip();
                         return d.create()->viewer().state().a == jobOf(d, "e2e-n2/frame_000000.png") && c != nullptr && c->frames() == 12 && c->settled();
                     },
                     "the second clip is the viewer's A and loaded", 20.0)
            .click("play it", byId(kResults, "##clip-play"))
            .waitFor("it plays",
                     [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && c->frame() >= 3; },
                     "the second clip advancing", 15.0)
            .check("the first clip's note is still on the first clip",
                   [](Driver& d) -> std::optional<std::string> {
                       const auto live = d.create()->model().notes().live();
                       if (live.size() != 1) {
                           return fmt::format("{} notes, expected 1", live.size());
                       }
                       if (live.front()->outputJob != jobOf(d, "e2e-n1.mp4") || !live.front()->outputFrame || *live.front()->outputFrame != 2) {
                           return std::string("the note is not on the first clip's frame 2");
                       }
                       return std::nullopt;
                   })
            .cleanup("pause", [](Driver& d) {
                if (auto* c = d.create()->viewer().clip(); c != nullptr && c->playing()) {
                    c->pause();
                }
                return StepResult::done();
            })
            .cleanup("clear the notes", [](Driver& d) { d.clearNotes(); return StepResult::done(); })
            .cleanup("remove the clips", [](Driver& d) { removeRenders(d, {"e2e-n1.mp4", "e2e-n2"}); return StepResult::done(); })
            .take());
}

} // namespace avgen::app::e2e
