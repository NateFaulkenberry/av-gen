// Studio E2E: the clip transport in Create's Results viewer has its full height and room above the Notes row, at the default,
// the smallest and a large window.

#include "app/e2e/tests_common.hpp"
#include "app/e2e/tests_ub.hpp"

#include <fmt/format.h>

namespace avgen::app::e2e {
using namespace ub;

namespace {

std::optional<std::string> transportVisible(Driver& d) {
    const std::string where = fmt::format("at {:.0f}x{:.0f}", d.windowWidth(), d.windowHeight());
    for (const char* id : {"##clip-back", "##clip-play", "##clip-forward", "##clip-scrub"}) {
        const Item* it = d.find(byId(kResults, id));
        if (it == nullptr) {
            return fmt::format("{}: {} is not drawn", where, id);
        }
        if (it->rect.y1 > it->clip.y1 + 0.5f || it->rect.y0 < it->clip.y0 - 0.5f || it->rect.x1 > it->clip.x1 + 0.5f ||
            it->rect.x0 < it->clip.x0 - 0.5f) {
            return fmt::format("{}: {} is cut off ({:.0f} pt of its {:.0f} hidden at the bottom)", where, id,
                               std::max(0.0f, it->rect.y1 - it->clip.y1), it->rect.y1 - it->rect.y0);
        }
    }
    return std::nullopt;
}

} // namespace

void addUiBatchTransportTests(std::vector<TestDef>& out) {
    T t("regress.clip-transport-room", "regress", "the clip's previous, play and next buttons are whole at every window size");
    t.screen("Create > Results viewer")
        .component("result viewer transport, notes row")
        .expect("with a clip shown, at the default, the smallest and a large window, the three buttons and the slider are "
                "fully inside the viewer")
        .tag("real-input")
        .tag("regress")
        .step("project", needProject, 20.0)
        .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
        .step("remember the window", [](Driver& d) {
            d.setNum("_w", d.windowWidth());
            d.setNum("_h", d.windowHeight());
            return StepResult::done();
        })
        .step("render a clip", [](Driver& d) { return renderClip(d, "renders/e2e-t1.mp4"); }, 60.0)
        .waitFor("its card is listed", [](Driver& d) { return d.create() != nullptr && cardOf(d, "e2e-t1.mp4") >= 0; },
                 "the clip's card", 90.0)
        .step("click the card", [](Driver& d) { return d.click(withIndex(byId(kResults, "##card"), cardOf(d, "e2e-t1.mp4"))); })
        .waitFor("the clip is shown",
                 [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && c->frames() == 12 && c->settled(); },
                 "the clip loaded", 30.0)
        .frames("settle", 10)
        .check("default size", transportVisible)
        .step("small window", [](Driver& d) { return d.resizeWindow(1280, 800); })
        .frames("settle", 30)
        .check("smallest window", transportVisible)
        .step("large window", [](Driver& d) { return d.resizeWindow(1920, 1080); })
        .frames("settle", 30)
        .check("large window", transportVisible)
        .cleanup("the window back", [](Driver& d) { return d.resizeWindow(static_cast<int>(d.num("_w")), static_cast<int>(d.num("_h"))); })
        .cleanup("remove the clip", [](Driver& d) { removeRenders(d, {"e2e-t1.mp4"}); return StepResult::done(); });
    out.push_back(t.take());
}

} // namespace avgen::app::e2e
