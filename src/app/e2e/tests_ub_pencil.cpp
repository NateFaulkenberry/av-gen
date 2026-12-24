// Studio E2E: the review viewer's pencil. D and a drag draw on the picture; Cmd+Z, Cmd+Shift+Z and Cmd+Y are the app's own undo
// and redo for the drawing; Send carries the marked picture and the clean one, the drawing leaves the list and its undo steps
// go with it, and the thread's message shows the marked picture.

#include "app/e2e/tests_common.hpp"
#include "app/e2e/tests_ub.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <filesystem>
#include <fstream>
#include <iterator>

namespace avgen::app::e2e {
using namespace ub;

namespace {

constexpr const char* kThread = "###create.thread";
constexpr const char* kHeader = "###create.header"; // the paused banner (Resume, Stop and keep changes, Stop and undo) is in the header

StepResult drawFrom(Driver& d, const char* chord, float u0, float v0, float u1, float v1) {
    const auto& panes = d.create()->viewer().panes();
    if (panes.empty() || !panes.front().ready) {
        return StepResult::fail("no picture");
    }
    const auto& im = panes.front().image;
    return d.dragHeld(chord, im.x + im.w * u0, im.y + im.h * v0, im.x + im.w * u1, im.y + im.h * v1, 10);
}

std::size_t openDrawings(Driver& d) { return d.create()->model().notes().openDrawings().size(); }

std::string fakeLogText(Driver& d) {
    std::ifstream in(d.outDir() / "fake-claude.jsonl");
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void addHeldDrawingTest(std::vector<TestDef>& out) {
    T t("regress.held-message-keeps-drawing", "regress", "a message held by a pause goes with the drawing made for it");
    t.screen("Create > Results, conversation")
        .component("review viewer pencil, composer, pause banner, edit history")
        .expect("with the request paused, a stroke is drawn on a clip and a message is sent: both are held; Resume sends the message once "
                "with the marked picture, and the drawing leaves the list and has no undo step");
    t.tag("real-input").tag("regress");
    t.step("project", needProject, 20.0)
        .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
        .step("render a clip", [](Driver& d) { return renderClip(d, "renders/e2e-p2.mov"); }, 60.0)
        .waitFor("its card is listed", [](Driver& d) { return d.create() != nullptr && cardOf(d, "e2e-p2.mov") >= 0; }, "the clip's card", 90.0)
        .type("a request that stops part-way", byId(kThread, "##message"), "ERROR-PART make the marker")
        .click("Send", exactly(kThread, "Send"))
        .waitFor("paused",
                 [](Driver& d) {
                     const auto* it = d.create()->model().log().newest();
                     return it != nullptr && ui::workspace::statusOf(*it) == ui::workspace::IterationStatus::Paused;
                 },
                 "the pause after the error", 30.0);
    showClip(t, "e2e-p2.mov")
        .step("D and drag: a line", [](Driver& d) { return drawFrom(d, "D", 0.2f, 0.3f, 0.6f, 0.5f); })
        .frames("settle", 6)
        .type("the message", byId(kThread, "##message"), "REVISE-PENCIL held with a drawing")
        .click("Send it", exactly(kThread, "Send"))
        .frames("settle", 10)
        .check("the message is held and the drawing is open",
               [](Driver& d) -> std::optional<std::string> {
                   return d.create()->model().waiting().size() == 1 && openDrawings(d) == 1
                              ? std::nullopt
                              : std::optional<std::string>("the message is not held, or the drawing is gone");
               })
        .click("Resume", exactly(kHeader, "Resume"))
        .waitFor("the message went and the work ends",
                 [](Driver& d) { return !d.create()->model().composerFacts(false).taskRunning && d.create()->model().waiting().empty(); },
                 "nothing held and nothing running", 40.0)
        .frames("settle", 15)
        .check("one request held the words and the marked picture",
               [](Driver& d) -> std::optional<std::string> {
                   std::ifstream in(d.outDir() / "fake-claude.jsonl");
                   int times = 0;
                   bool marked = false;
                   for (std::string line; std::getline(in, line);) {
                       if (line.find("REVISE-PENCIL held with a drawing") != std::string::npos && line.find("\"event\":\"user\"") != std::string::npos) {
                           ++times;
                           marked = line.find("[drawing]") != std::string::npos && line.find("-marked.png") != std::string::npos;
                       }
                   }
                   return times == 1 && marked ? std::nullopt
                                               : std::optional<std::string>(fmt::format("given {} times, {} the marked picture", times, marked ? "with" : "without"));
               })
        .check("the drawing left the list and has no undo step",
               [](Driver& d) -> std::optional<std::string> {
                   if (openDrawings(d) != 0) {
                       return std::string("the drawing is still open");
                   }
                   for (const std::string& label : d.historyLabels()) {
                       if (label.starts_with("Draw")) {
                           return fmt::format("the history still holds \"{}\"", label);
                       }
                   }
                   return std::nullopt;
               })
        .cleanup("what is held", [](Driver& d) { d.create()->model().clearWaiting(); return StepResult::done(); })
        .cleanup("put the viewer's mode back", restoreModeStep)
        .cleanup("remove its drawing", [](Driver& d) { removeNotesOn(d, {"e2e-p2.mov"}); return StepResult::done(); })
        .cleanup("remove the clip", [](Driver& d) { removeRenders(d, {"e2e-p2.mov"}); return StepResult::done(); })
        .cleanup("let go of the keyboard", [](Driver& d) { return d.key("Escape"); })
        .cleanup("undo the marker", [](Driver& d) { return d.key("Cmd+Z"); });
    out.push_back(t.take());
}

} // namespace

void addUiBatchPencilTests(std::vector<TestDef>& out) {
    addHeldDrawingTest(out);
    T t("regress.pencil-draw-undo-send", "regress",
        "D and a drag draw on a clip frame; undo and redo are the app's; Send carries the marked picture and the clean one");
    t.screen("Create > Results, conversation")
        .component("review viewer pencil, notes list, edit history, thread")
        .expect("holding D and dragging on a clip's picture draws a stroke and Shift+D an arrow; the drawings are listed above the "
                "message box; Cmd+Z takes the last one back and Cmd+Shift+Z or Cmd+Y brings it back, with the Edit menu naming "
                "it; Send sends the words with the marked picture and the clean frame; afterwards the drawings are not listed, "
                "have no undo steps, and the thread's message shows the marked picture");
    t.tag("real-input").tag("regress");
    t.step("project", needProject, 20.0)
        .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
        .step("render a clip", [](Driver& d) { return renderClip(d, "renders/e2e-p1.mov"); }, 60.0)
        .waitFor("its card is listed", [](Driver& d) { return d.create() != nullptr && cardOf(d, "e2e-p1.mov") >= 0; }, "the clip's card", 90.0)
        .step("click the card", [](Driver& d) { return clickCard(d, jobOf(d, "e2e-p1.mov")); })
        .waitFor("the clip is shown",
                 [](Driver& d) {
                     auto* c = d.create()->viewer().clip();
                     return d.create()->viewer().state().a == jobOf(d, "e2e-p1.mov") && c != nullptr && c->frames() == 12 && c->settled();
                 },
                 "the clip loaded", 30.0)
        .step("show the clip alone", aloneStep)
        .step("seek to frame 3", [](Driver& d) { d.create()->viewer().clip()->seek(3); return StepResult::done(); })
        .waitFor("frame 3", [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && c->settled() && c->frame() == 3; }, "frame 3", 10.0)
        .step("D and drag: a line", [](Driver& d) { return drawFrom(d, "D", 0.2f, 0.3f, 0.6f, 0.5f); })
        .frames("settle", 6)
        .check("one drawing, on the clip's frame, and no note or field was made",
               [](Driver& d) -> std::optional<std::string> {
                   if (openDrawings(d) != 1) {
                       return fmt::format("{} drawings, expected 1", openDrawings(d));
                   }
                   const auto* n = d.create()->model().notes().openDrawings().front();
                   if (!n->outputFrame || *n->outputFrame != 3 || n->shape != "line") {
                       return std::string("the drawing is not a line on frame 3");
                   }
                   if (d.create()->notes().composing() || d.create()->model().notes().live().size() != 1) {
                       return std::string("a note was started");
                   }
                   return std::nullopt;
               })
        .step("Shift+D and drag: an arrow", [](Driver& d) { return drawFrom(d, "Shift+D", 0.2f, 0.7f, 0.7f, 0.7f); })
        .frames("settle", 6)
        .capture("pencil-drawn")
        .check("two drawings are listed above the message box, and the Edit menu names the undo",
               [](Driver& d) -> std::optional<std::string> {
                   if (openDrawings(d) != 2) {
                       return fmt::format("{} drawings, expected 2", openDrawings(d));
                   }
                   const Item* box = d.find(byId(kThread, "##message"));
                   if (box == nullptr) {
                       return std::string("no message box");
                   }
                   for (int i = 0; i < 2; ++i) {
                       const Item* del = d.find(exactly(kThread, "Delete", i));
                       if (del == nullptr || del->rect.y1 > box->rect.y0) {
                           return fmt::format("drawing {} is not listed above the message box", i + 1);
                       }
                   }
                   return d.undoLabel() == "Draw Arrow" ? std::nullopt
                                                        : std::optional<std::string>("the next undo is \"" + d.undoLabel() + "\"");
               })
        .key("Cmd+Z", "Cmd+Z")
        .frames("settle", 4)
        .check("Cmd+Z took the arrow back", [](Driver& d) -> std::optional<std::string> {
            return openDrawings(d) == 1 ? std::nullopt : std::optional<std::string>(fmt::format("{} drawings", openDrawings(d)));
        })
        .key("Cmd+Shift+Z", "Cmd+Shift+Z")
        .frames("settle", 4)
        .check("Cmd+Shift+Z brought it back", [](Driver& d) -> std::optional<std::string> {
            return openDrawings(d) == 2 ? std::nullopt : std::optional<std::string>(fmt::format("{} drawings", openDrawings(d)));
        })
        .key("Cmd+Z", "Cmd+Z")
        .frames("settle", 4)
        .key("Cmd+Y", "Cmd+Y")
        .frames("settle", 4)
        .check("Cmd+Y brought it back too", [](Driver& d) -> std::optional<std::string> {
            return openDrawings(d) == 2 ? std::nullopt : std::optional<std::string>(fmt::format("{} drawings", openDrawings(d)));
        })
        .type("the words", byId(kThread, "##message"), "REVISE-PENCIL make that bigger")
        .click("Send", exactly(kThread, "Send"))
        .waitFor("the request ends",
                 [](Driver& d) {
                     const auto rows = d.create()->threadRows();
                     return !d.create()->model().composerFacts(false).taskRunning && !rows.empty() &&
                            rows.back().kind == ui::workspace::ThreadRowKind::Orchestrator &&
                            rows.back().text.find("Revised") != std::string::npos;
                 },
                 "the reply", 40.0)
        .frames("settle", 15)
        .check("the request carried the words, the drawing and the marked and clean pictures",
               [](Driver& d) -> std::optional<std::string> {
                   const std::string log = fakeLogText(d);
                   for (const char* needle : {"REVISE-PENCIL make that bigger", "[drawing]", "marked picture", "clean original", "-marked.png", "-clean.png"}) {
                       if (log.find(needle) == std::string::npos) {
                           return fmt::format("the orchestrator was not given \"{}\"", needle);
                       }
                   }
                   return std::nullopt;
               })
        .check("the marked picture and the clean frame are files in the project",
               [](Driver& d) -> std::optional<std::string> {
                   const auto folder = std::filesystem::path(d.store().session.project.folder);
                   std::size_t marked = 0;
                   for (const auto& n : d.create()->model().notes().all()) {
                       if (n.kind == "drawing" && n.status == "sent" && !n.marked.empty() && std::filesystem::exists(folder / n.marked)) {
                           ++marked;
                       }
                   }
                   return marked == 2 ? std::nullopt : std::optional<std::string>(fmt::format("{} sent drawings with a marked picture, expected 2", marked));
               })
        .check("the drawings left the list and have no undo steps; Undo is not Draw",
               [](Driver& d) -> std::optional<std::string> {
                   if (openDrawings(d) != 0) {
                       return std::string("a drawing is still open");
                   }
                   if (d.find(exactly(kThread, "Delete")) != nullptr) {
                       return std::string("a Delete is still above the message box");
                   }
                   for (const std::string& label : d.historyLabels()) {
                       if (label.starts_with("Draw")) {
                           return fmt::format("the history still holds \"{}\"", label);
                       }
                   }
                   return std::nullopt;
               })
        .check("the thread's message shows the marked picture",
               [](Driver& d) -> std::optional<std::string> {
                   for (const auto& r : d.create()->threadRows()) {
                       if (r.kind == ui::workspace::ThreadRowKind::Person && r.drawings == 2 && r.feedbackImages.size() == 1) {
                           return std::nullopt;
                       }
                   }
                   return std::string("no message in the thread shows the drawing");
               })
        .cleanup("put the viewer's mode back", restoreModeStep)
        .cleanup("remove its notes", [](Driver& d) { removeNotesOn(d, {"e2e-p1.mov"}); return StepResult::done(); })
        .cleanup("remove the clip", [](Driver& d) { removeRenders(d, {"e2e-p1.mov"}); return StepResult::done(); });
    tidyMessageBox(t);
    out.push_back(t.take());
}

} // namespace avgen::app::e2e
