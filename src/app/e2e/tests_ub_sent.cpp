// Studio E2E: the notes (the notes redesign). Open notes sit above the message box in the chat column, grow up to a cap and
// scroll; Send carries the typed words and every open note as one request, and the notes leave the list (they stay stored with
// the request, and the thread shows them). There is no Request revision button and no Resolved checkbox.

#include "app/e2e/tests_common.hpp"
#include "app/e2e/tests_ub.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <fstream>
#include <iterator>

namespace avgen::app::e2e {
using namespace ub;

namespace {

constexpr const char* kThread = "###create.thread";

StepResult pinAt(Driver& d, float u, float v) {
    const auto& panes = d.create()->viewer().panes();
    if (panes.empty() || !panes.front().ready) {
        return StepResult::fail("no picture");
    }
    const auto& im = panes.front().image;
    return d.dragHeld("Space", im.x + im.w * u, im.y + im.h * v, im.x + im.w * u, im.y + im.h * v, 0);
}

std::string fakeLogText(Driver& d) {
    std::ifstream in(d.outDir() / "fake-claude.jsonl");
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// The notes' list window (a child of the conversation panel), or null.
ImGuiWindow* notesWindow() {
    ImGuiContext* g = ImGui::GetCurrentContext();
    for (ImGuiWindow* w : g->Windows) {
        if (w->WasActive && std::string_view(w->Name).find("notes-list") != std::string_view::npos) {
            return w;
        }
    }
    return nullptr;
}

T& clipWithTwoNotes(T& t, const std::string& clip) {
    t.step("project", needProject, 20.0)
        .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
        .step("render a clip", [clip](Driver& d) { return renderClip(d, "renders/" + clip); }, 60.0)
        .waitFor("its card is listed", [clip](Driver& d) { return d.create() != nullptr && cardOf(d, clip) >= 0; }, "the clip's card", 90.0)
        .step("click the card", [clip](Driver& d) { return clickCard(d, jobOf(d, clip)); })
        .waitFor("the clip is shown",
                 [clip](Driver& d) { auto* c = d.create()->viewer().clip(); return d.create()->viewer().state().a == jobOf(d, clip) && c != nullptr && c->frames() == 12 && c->settled(); },
                 "the clip loaded", 30.0)
        .step("show the clip alone", aloneStep)
        .step("seek to frame 2", [](Driver& d) { d.create()->viewer().clip()->seek(2); return StepResult::done(); })
        .waitFor("frame 2", [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && c->settled() && c->frame() == 2; }, "frame 2", 10.0)
        .step("first pin", [](Driver& d) { return pinAt(d, 0.3f, 0.4f); })
        .frames("let the field open", 6)
        .step("type", [](Driver& d) { return d.create()->notes().composing() ? d.typeText("first note") : StepResult::fail("no field"); })
        .key("Enter", "Enter")
        .frames("settle", 6)
        .step("a moment for the scene probe", [](Driver& d) { return d.wait(30); });
    showClip(t, clip)
        .step("seek to frame 5", [](Driver& d) { d.create()->viewer().clip()->seek(5); return StepResult::done(); })
        .waitFor("frame 5", [](Driver& d) { auto* c = d.create()->viewer().clip(); return c != nullptr && c->settled() && c->frame() == 5; }, "frame 5", 10.0)
        .step("second pin", [](Driver& d) { return pinAt(d, 0.7f, 0.6f); })
        .frames("let the field open", 6)
        .step("type", [](Driver& d) { return d.create()->notes().composing() ? d.typeText("second note") : StepResult::fail("no field"); })
        .key("Enter", "Enter")
        .frames("settle", 6);
    return t;
}

} // namespace

void addUiBatchSentTests(std::vector<TestDef>& out) {
    {
        T t("regress.notes-sent-with-message", "regress", "notes sit above the message box; Send carries the words and the notes, and they leave the list");
        t.screen("Create > Conversation, Notes")
            .component("notes list, composer, thread")
            .expect("two notes on a clip are listed above the message box (not under the viewer), with no Request revision "
                    "button and no Resolved checkbox; typing words and pressing Send starts one request carrying the words and "
                    "both notes; afterwards the list is empty, the notes are stored as sent, and the thread's message lists them");
        t.tag("real-input").tag("regress");
        clipWithTwoNotes(t, "e2e-s1.mov")
            .capture("notes-above-the-box")
            .check("both notes are above the message box, in the chat column, with their actions",
                   [](Driver& d) -> std::optional<std::string> {
                       const Item* box = d.find(byId(kThread, "##message"));
                       if (box == nullptr) {
                           return std::string("no message box");
                       }
                       for (int i = 0; i < 2; ++i) {
                           for (const char* label : {"Edit", "Delete", "Open in Inspect"}) {
                               const Item* it = d.find(exactly(kThread, label, i));
                               if (it == nullptr) {
                                   return fmt::format("note {} has no {} in the chat column", i + 1, label);
                               }
                               if (it->rect.y1 > box->rect.y0) {
                                   return fmt::format("note {}'s {} is not above the message box", i + 1, label);
                               }
                           }
                       }
                       if (d.find(exactly(kResults, "Edit")) != nullptr) {
                           return std::string("a note's Edit is still under the viewer");
                       }
                       return std::nullopt;
                   })
            .check("no Request revision button, no Resolved checkbox, no Resolve",
                   [](Driver& d) -> std::optional<std::string> {
                       for (const char* label : {"Request revision", "Resolved", "Resolve", "Resolve it", "Resolve them"}) {
                           if (d.find(in("", label)) != nullptr) {
                               return fmt::format("\"{}\" is on screen", label);
                           }
                       }
                       return std::nullopt;
                   })
            .type("the words", byId(kThread, "##message"), "REVISE-NOTES make it warmer")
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
            .check("the request carried the words and both notes",
                   [](Driver& d) -> std::optional<std::string> {
                       const std::string log = fakeLogText(d);
                       for (const char* needle : {"REVISE-NOTES make it warmer", "first note", "second note"}) {
                           if (log.find(needle) == std::string::npos) {
                               return fmt::format("the orchestrator was not given \"{}\"", needle);
                           }
                       }
                       return std::nullopt;
                   })
            .check("the list is empty, with no Resolve, and the notes are kept as sent",
                   [](Driver& d) -> std::optional<std::string> {
                       for (const char* label : {"Edit", "Delete", "Go to frame", "Open in Inspect", "Resolve"}) {
                           if (d.find(exactly(kThread, label)) != nullptr || d.find(exactly(kResults, label)) != nullptr) {
                               return fmt::format("\"{}\" is still on screen", label);
                           }
                       }
                       std::size_t sent = 0;
                       for (const auto& n : d.create()->model().notes().all()) {
                           sent += n.status == "sent" && n.outputJob == jobOf(d, "e2e-s1.mov") ? 1 : 0;
                       }
                       return sent == 2 ? std::nullopt : std::optional<std::string>(fmt::format("{} sent notes, expected 2", sent));
                   })
            .check("the thread's message lists the notes sent with it",
                   [](Driver& d) -> std::optional<std::string> {
                       for (const auto& r : d.create()->threadRows()) {
                           if (r.kind == ui::workspace::ThreadRowKind::Person && r.feedback == r.feedbackLines.size() &&
                               std::count(r.feedbackLines.begin(), r.feedbackLines.end(), std::string("first note")) == 1 &&
                               std::count(r.feedbackLines.begin(), r.feedbackLines.end(), std::string("second note")) == 1) {
                               return std::nullopt;
                           }
                       }
                       return std::string("no message in the thread lists the two notes");
                   })
            .cleanup("put the viewer's mode back", restoreModeStep)
            .cleanup("remove its notes", [](Driver& d) { removeNotesOn(d, {"e2e-s1.mov"}); return StepResult::done(); })
            .cleanup("remove the clip", [](Driver& d) { removeRenders(d, {"e2e-s1.mov"}); return StepResult::done(); })
            .cleanup("click the message box", [](Driver& d) { return d.click(byId(kThread, "##message")); })
            .cleanup("select all", [](Driver& d) { return d.key("Cmd+A"); })
            .cleanup("delete", [](Driver& d) { return d.key("Backspace"); })
            .cleanup("let go of the keyboard", [](Driver& d) { return d.key("Escape"); });
        out.push_back(t.take());
    }
    {
        T t("regress.notes-list-capped", "regress", "many notes: the list is capped and scrolls, and the chat stays visible");
        t.screen("Create > Conversation, Notes")
            .component("notes list, conversation layout")
            .expect("with nine notes on a clip the list above the message box stops growing at a third of the column (240 pt at "
                    "most) and scrolls, the message box stays on screen and the conversation keeps a usable height");
        t.tag("real-input").tag("regress");
        clipWithTwoNotes(t, "e2e-s2.mov");
        for (int i = 0; i < 7; ++i) {
            showClip(t, "e2e-s2.mov")
                .step("pin", [i](Driver& d) { return pinAt(d, 0.1f + 0.1f * static_cast<float>(i), (i % 2 == 0) ? 0.15f : 0.85f); })
                .frames("let the field open", 6)
                .step("type", [i](Driver& d) { return d.create()->notes().composing() ? d.typeText(fmt::format("note {}", i + 3)) : StepResult::fail("no field"); })
                .key("Enter", "Enter")
                .frames("settle", 4);
        }
        t.frames("settle", 10)
            .capture("notes-capped")
            .check("the list is capped and scrolls, the box and the conversation are on screen",
                   [](Driver& d) -> std::optional<std::string> {
                       ImGuiWindow* w = notesWindow();
                       if (w == nullptr) {
                           return std::string("no notes list");
                       }
                       const Item* box = d.find(byId(kThread, "##message"));
                       if (box == nullptr || box->rect.y1 > box->clip.y1 + 0.5f) {
                           return std::string("the message box is not fully on screen");
                       }
                       ImGuiWindow* parent = w->ParentWindow;
                       if (w->Size.y > 240.5f || (parent != nullptr && w->Size.y > parent->Size.y * 0.34f)) {
                           return fmt::format("the list is {:.0f} pt tall in a {:.0f} pt column", w->Size.y, parent != nullptr ? parent->Size.y : 0.0f);
                       }
                       if (w->ScrollMax.y <= 0.0f) {
                           return std::string("nine notes do not scroll in the list");
                       }
                       if (w->Pos.y + w->Size.y > box->rect.y0 + 0.5f) {
                           return std::string("the list reaches the message box");
                       }
                       for (ImGuiWindow* c : ImGui::GetCurrentContext()->Windows) {
                           if (c->WasActive && std::string_view(c->Name).find("/thread_") != std::string_view::npos && c->Size.y < 59.0f) {
                               return fmt::format("the conversation is squeezed to {:.0f} pt", c->Size.y);
                           }
                       }
                       return std::nullopt;
                   })
            .cleanup("put the viewer's mode back", restoreModeStep)
            .cleanup("remove its notes", [](Driver& d) { removeNotesOn(d, {"e2e-s2.mov"}); return StepResult::done(); })
            .cleanup("remove the clip", [](Driver& d) { removeRenders(d, {"e2e-s2.mov"}); return StepResult::done(); });
        out.push_back(t.take());
    }
}

} // namespace avgen::app::e2e
