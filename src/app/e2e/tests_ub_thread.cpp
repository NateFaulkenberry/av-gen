// Studio E2E: a tool's failure sits in the thread where it happened, folded to one line, before the orchestrator's closing
// words (which stay last). Real input: the message is typed and sent; an error's line is clicked.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "ui/workspace/create_workspace.hpp"

#include <fmt/format.h>

namespace avgen::app::e2e {
namespace {

constexpr const char* kThread = "###create.thread";
using ui::workspace::ThreadRow;
using ui::workspace::ThreadRowKind;

// The error rows of the newest iteration (the conversation holds every earlier test's too).
std::vector<const ThreadRow*> errorsOf(const std::vector<ThreadRow>& rows) {
    std::vector<const ThreadRow*> out;
    std::string newest;
    for (const ThreadRow& r : rows) {
        if (r.kind == ThreadRowKind::Orchestrator && r.text.find("Both edits were refused") != std::string::npos) {
            newest = r.iteration;
        }
    }
    for (const ThreadRow& r : rows) {
        if (r.kind == ThreadRowKind::Error && r.iteration == newest) {
            out.push_back(&r);
        }
    }
    return out;
}

bool finished(Driver& d) {
    if (d.create() == nullptr || d.create()->model().composerFacts(false).taskRunning) {
        return false;
    }
    for (const ThreadRow& r : d.create()->threadRows()) {
        if (r.kind == ThreadRowKind::Orchestrator && r.text.find("Both edits were refused") != std::string::npos) {
            return true;
        }
    }
    return false;
}

} // namespace

void addUiBatchThreadTests(std::vector<TestDef>& out) {
    out.push_back(
        T("regress.thread-errors-inline", "regress", "tool errors sit in the thread where they happened, folded, before the closing message")
            .screen("Create > Conversation")
            .component("thread, tool error row")
            .expect("a request whose agent makes two failing tool calls and then answers shows, in order: the agent's words, the "
                    "two errors each folded to one line (the tool and the first line of what it said), then the closing "
                    "message as the last row; a click on an error's line opens it")
            .tag("real-input")
            .tag("regress")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .type("the message", byId(kThread, "##message"), "INLINE-ERRORS try two edits")
            .click("Send", exactly(kThread, "Send"))
            .waitFor("the request ends", [](Driver& d) { return finished(d); }, "the closing message in the thread", 40.0)
            .frames("settle", 10)
            .check("the closing message is the last row, the errors come before it, in order, folded",
                   [](Driver& d) -> std::optional<std::string> {
                       const auto rows = d.create()->threadRows();
                       const auto errors = errorsOf(rows);
                       if (errors.size() != 2) {
                           return fmt::format("{} error rows, expected 2", errors.size());
                       }
                       if (rows.back().kind != ThreadRowKind::Orchestrator ||
                           rows.back().text.find("Both edits were refused") == std::string::npos) {
                           return std::string("the closing message is not the last row");
                       }
                       std::size_t firstAt = 0;
                       std::size_t secondAt = 0;
                       for (std::size_t i = 0; i < rows.size(); ++i) {
                           if (&rows[i] == errors[0]) {
                               firstAt = i;
                           }
                           if (&rows[i] == errors[1]) {
                               secondAt = i;
                           }
                       }
                       if (!(firstAt < secondAt && secondAt + 1 < rows.size())) {
                           return std::string("the errors are not in order before the closing message");
                       }
                       // The agent's opening words come before the first error (chronological, not grouped below).
                       bool opening = false;
                       for (std::size_t i = 0; i < firstAt; ++i) {
                           opening = opening || (rows[i].kind == ThreadRowKind::Orchestrator && rows[i].text.find("Trying two edits") != std::string::npos);
                       }
                       if (!opening) {
                           return std::string("the agent's opening words are not before the first error");
                       }
                       if (!errors[0]->folded || !errors[1]->folded) {
                           return std::string("an error is not folded");
                       }
                       if (d.create()->rowOpen(errors[0]->key) || d.create()->rowOpen(errors[1]->key)) {
                           return std::string("an error starts open");
                       }
                       return std::nullopt;
                   })
            .click("click the first error's line", withIndex(byId(kThread, "##error-fold"), 0))
            .frames("settle", 6)
            .check("the first error opens and the second stays folded",
                   [](Driver& d) -> std::optional<std::string> {
                       const auto rows = d.create()->threadRows();
                       const auto errors = errorsOf(rows);
                       if (errors.size() != 2) {
                           return std::string("the errors are gone");
                       }
                       if (!d.create()->rowOpen(errors[0]->key)) {
                           return std::string("the click did not open the first error");
                       }
                       if (d.create()->rowOpen(errors[1]->key)) {
                           return std::string("the second error opened too");
                       }
                       return std::nullopt;
                   })
            .cleanup("fold it again", [](Driver& d) {
                const auto rows = d.create()->threadRows();
                       const auto errors = errorsOf(rows);
                if (!errors.empty() && d.create()->rowOpen(errors[0]->key) && d.find(withIndex(byId(kThread, "##error-fold"), 0)) != nullptr) {
                    return d.click(withIndex(byId(kThread, "##error-fold"), 0));
                }
                return StepResult::done();
            })
            .cleanup("click the message box", [](Driver& d) { return d.click(byId(kThread, "##message")); })
            .cleanup("select all", [](Driver& d) { return d.key("Cmd+A"); })
            .cleanup("delete", [](Driver& d) { return d.key("Backspace"); })
            .cleanup("let go of the keyboard", [](Driver& d) { return d.key("Escape"); })
            .take());
}

} // namespace avgen::app::e2e
