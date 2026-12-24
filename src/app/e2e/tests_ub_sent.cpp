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
constexpr const char* kHeader = "###create.header"; // the paused banner (Resume, Stop and keep changes, Stop and undo) is in the header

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

// The request Claude Code read that holds `words`, as it was given it, and how many there are.
std::pair<std::string, int> requestWith(Driver& d, const std::string& words) {
    std::ifstream in(d.outDir() / "fake-claude.jsonl");
    std::pair<std::string, int> out{{}, 0};
    for (std::string line; std::getline(in, line);) {
        const auto r = nlohmann::json::parse(line, nullptr, false);
        if (r.is_object() && r.value("event", "") == "user") {
            if (std::string text = r.value("text", ""); text.find(words) != std::string::npos) {
                out = {std::move(text), out.second + 1};
            }
        }
    }
    return out;
}

T& clipShown(T& t, const std::string& clip) {
    return t.step("project", needProject, 20.0)
        .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
        .step("render a clip", [clip](Driver& d) { return renderClip(d, "renders/" + clip); }, 60.0)
        .waitFor("its card is listed", [clip](Driver& d) { return d.create() != nullptr && cardOf(d, clip) >= 0; }, "the clip's card", 90.0)
        .step("click the card", [clip](Driver& d) { return clickCard(d, jobOf(d, clip)); })
        .waitFor("the clip is shown",
                 [clip](Driver& d) { auto* c = d.create()->viewer().clip(); return d.create()->viewer().state().a == jobOf(d, clip) && c != nullptr && c->frames() == 12 && c->settled(); },
                 "the clip loaded", 30.0)
        .step("show the clip alone", aloneStep);
}

T& twoNotes(T& t, const std::string& clip) {
    showClip(t, clip)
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

T& clipWithTwoNotes(T& t, const std::string& clip) {
    clipShown(t, clip);
    return twoNotes(t, clip);
}

bool nothingHeldOrRunning(Driver& d) {
    return !d.create()->model().composerFacts(false).taskRunning && d.create()->model().waiting().empty();
}

std::optional<std::string> bothNotesSent(Driver& d, const std::string& clip) {
    std::size_t sent = 0;
    for (const auto& n : d.create()->model().notes().all()) {
        sent += n.status == "sent" && n.outputJob == jobOf(d, clip) ? 1 : 0;
    }
    if (sent != 2) {
        return fmt::format("{} sent notes, expected 2", sent);
    }
    return d.find(exactly(kThread, "Delete")) != nullptr ? std::optional<std::string>("a note is still in the list") : std::nullopt;
}

T& tidy(T& t, const std::string& clip) {
    return t.cleanup("what is held", [](Driver& d) { d.create()->model().clearWaiting(); return StepResult::done(); })
        .cleanup("put the viewer's mode back", restoreModeStep)
        .cleanup("remove its notes", [clip](Driver& d) { removeNotesOn(d, {clip}); return StepResult::done(); })
        .cleanup("remove the clip", [clip](Driver& d) { removeRenders(d, {clip}); return StepResult::done(); })
        .cleanup("let go of the keyboard", [](Driver& d) { return d.key("Escape"); });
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
        T t("regress.held-message-keeps-notes", "regress", "a message held by a pause goes with the notes made for it");
        t.screen("Create > Conversation, Notes")
            .component("composer, notes list, pause banner")
            .expect("with the request paused, two notes are made on a clip and a message is sent: it is held and the notes stay in the "
                    "list; Resume sends the message once, with both notes, and the list is empty");
        t.tag("real-input").tag("regress");
        clipShown(t, "e2e-h1.mov")
            .type("a request that stops part-way", byId(kThread, "##message"), "ERROR-PART make the marker")
            .click("Send", exactly(kThread, "Send"))
            .waitFor("paused",
                     [](Driver& d) {
                         const auto* it = d.create()->model().log().newest();
                         return it != nullptr && ui::workspace::statusOf(*it) == ui::workspace::IterationStatus::Paused;
                     },
                     "the pause after the error", 30.0);
        twoNotes(t, "e2e-h1.mov")
            .type("the message", byId(kThread, "##message"), "REVISE-NOTES some of the background")
            .click("Send it", exactly(kThread, "Send"))
            .frames("settle", 10)
            .check("the message is held and both notes are in the list",
                   [](Driver& d) -> std::optional<std::string> {
                       if (d.create()->model().waiting() != std::vector<std::string>{"REVISE-NOTES some of the background"}) {
                           return std::string("the message is not held");
                       }
                       return d.find(exactly(kThread, "Delete", 1)) == nullptr ? std::optional<std::string>("the notes left the list")
                                                                              : std::nullopt;
                   })
            .capture("held-with-its-notes")
            .click("Resume", exactly(kHeader, "Resume"))
            .waitFor("the message went and the work ends", nothingHeldOrRunning, "nothing held and nothing running", 40.0)
            .frames("settle", 15)
            .check("it was given once, with both notes",
                   [](Driver& d) -> std::optional<std::string> {
                       const auto [text, times] = requestWith(d, "REVISE-NOTES some of the background");
                       if (times != 1) {
                           return fmt::format("the message was given {} times", times);
                       }
                       for (const char* note : {"first note", "second note"}) {
                           if (text.find(note) == std::string::npos) {
                               return fmt::format("the message went without \"{}\"", note);
                           }
                       }
                       return std::nullopt;
                   })
            .check("the notes are sent and off the list", [](Driver& d) { return bothNotesSent(d, "e2e-h1.mov"); })
            .capture("sent-with-its-notes");
        tidy(t, "e2e-h1.mov").cleanup("undo the marker", [](Driver& d) { return d.key("Cmd+Z"); });
        out.push_back(t.take());
    }
    {
        T t("regress.held-message-waits-for-typing", "regress", "a held message waits while a note's words are being typed");
        t.screen("Create > Conversation, Notes")
            .component("notes list")
            .expect("while a note's words are being changed a held message does not go, and the note keeps its field; Enter saves the "
                    "words, and the message goes with them");
        t.tag("real-input").tag("regress");
        clipShown(t, "e2e-h2.mov")
            .type("a request", byId(kThread, "##message"), "MODEL-A hello")
            .click("Send", exactly(kThread, "Send"))
            .waitFor("it is answered",
                     [](Driver& d) {
                         const auto* it = d.create()->model().log().newest();
                         return nothingHeldOrRunning(d) && it != nullptr && ui::workspace::statusOf(*it) == ui::workspace::IterationStatus::Done;
                     },
                     "the reply", 40.0);
        twoNotes(t, "e2e-h2.mov")
            .click("Edit the first note", exactly(kThread, "Edit"))
            .frames("let the field open", 6)
            .step("select all", [](Driver& d) { return d.key("Cmd+A"); })
            .step("type", [](Driver& d) { return d.typeText("wider hills"); })
            .step("a message is held", [](Driver& d) { d.create()->model().queue("REVISE-NOTES while typing"); return StepResult::done(); })
            .frames("time for it to go", 60)
            .check("it waits, and the note is still being typed",
                   [](Driver& d) -> std::optional<std::string> {
                       if (d.create()->model().waiting().size() != 1 || requestWith(d, "REVISE-NOTES while typing").second != 0) {
                           return std::string("the message went while the note was being typed");
                       }
                       return d.create()->notes().typing() ? std::nullopt : std::optional<std::string>("the note's field closed");
                   })
            .key("Enter", "Enter")
            .waitFor("the message went", nothingHeldOrRunning, "nothing held and nothing running", 40.0)
            .frames("settle", 15)
            .check("it went once, with the words typed",
                   [](Driver& d) -> std::optional<std::string> {
                       const auto [text, times] = requestWith(d, "REVISE-NOTES while typing");
                       if (times != 1 || text.find("wider hills") == std::string::npos || text.find("second note") == std::string::npos) {
                           return fmt::format("given {} times, or without the notes' words", times);
                       }
                       return std::nullopt;
                   })
            .check("the notes are sent and off the list", [](Driver& d) { return bothNotesSent(d, "e2e-h2.mov"); });
        tidy(t, "e2e-h2.mov");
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
