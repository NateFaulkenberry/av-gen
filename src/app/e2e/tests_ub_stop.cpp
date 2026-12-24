// Studio E2E: while an agent of the request works, Stop is in the composer, beside Send once words are typed; Stop stops the whole
// request, the art agent's Blender with it.

#include "app/e2e/tests_common.hpp"
#include "app/e2e/tests_ub.hpp"
#include "app/engine.hpp"
#include "scene/composition.hpp"

#include <fmt/format.h>

#include <cmath>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <sys/types.h>

namespace avgen::app::e2e {

namespace {

constexpr const char* kThread = "###create.thread";
constexpr const char* kHeader = "###create.header"; // the paused banner (Resume, Stop and keep changes, Stop and undo) is in the header
constexpr const char* kStopLabel = "\xee\x86\xb2##composer-stop"; // the Stop pill: an X
namespace fs = std::filesystem;

// The pids file the fake Blender wrote ("<blender pid> <its child pid>"), wherever the run's folder put it.
std::pair<long, long> pidsOf(Driver& d) {
    std::error_code ec;
    for (const auto& e : fs::recursive_directory_iterator(d.projectFile().parent_path(), fs::directory_options::skip_permission_denied, ec)) {
        if (e.path().filename() == "e2e_stop.pids") {
            std::ifstream in(e.path());
            long a = 0;
            long b = 0;
            if (in >> a >> b) {
                return {a, b};
            }
        }
    }
    return {0, 0};
}

// What the thread says became of the person's message, and whether the orchestrator said `text`.
std::string stateOf(Driver& d, const std::string& message) {
    std::string state;
    for (const auto& r : d.create()->threadRows()) {
        if (r.kind == ui::workspace::ThreadRowKind::Person && r.text == message) {
            state = r.state;
        }
    }
    return state;
}

bool answered(Driver& d, const std::string& text) {
    for (const auto& r : d.create()->threadRows()) {
        if (r.kind == ui::workspace::ThreadRowKind::Orchestrator && r.text.find(text) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool alive(long pid) { return pid > 0 && ::kill(static_cast<pid_t>(pid), 0) == 0; }

} // namespace

void addUiBatchStopTests(std::vector<TestDef>& out) {
    out.push_back(
        T("regress.stop-while-agent-works", "regress", "Send and the Stop pill are always in the composer, enabled when they can act; Stop stops the art agent's request")
            .screen("Create > composer")
            .component("composer buttons, stop, art agent, Blender")
            .expect("idle, Send and the Stop pill are both there, Send disabled with an empty box and Stop disabled; while the art agent "
                    "runs a long job, Stop is enabled; words typed in the box enable Send, which gives them to the orchestrator without ending the art agent's work; Stop ends the "
                    "request as stopped, with the art agent's Blender and its child gone")
            .tag("real-input")
            .tag("regress")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .frames("settle", 6)
            .check("idle: Send and Stop are both there, both disabled with an empty box",
                   [](Driver& d) -> std::optional<std::string> {
                       const Item* stop = d.find(byId(kThread, kStopLabel));
                       const Item* send = d.find(exactly(kThread, "Send"));
                       if (stop == nullptr || send == nullptr) {
                           return std::string("Send or the Stop pill is not drawn while nothing works");
                       }
                       if (!stop->disabled) {
                           return std::string("the Stop pill is enabled while nothing works");
                       }
                       if (!send->disabled) {
                           return std::string("Send is enabled with an empty box");
                       }
                       return std::nullopt;
                   })
            .step("remember where they are", [](Driver& d) {
                const Item* stop = d.find(byId(kThread, kStopLabel));
                const Item* send = d.find(exactly(kThread, "Send"));
                if (stop == nullptr || send == nullptr) {
                    return StepResult::fail("no buttons");
                }
                d.setNum("_stopX", stop->rect.x0);
                d.setNum("_sendX", send->rect.x0);
                d.setNum("_sendW", send->rect.x1 - send->rect.x0);
                return StepResult::done();
            })
            .type("the request", byId(kThread, "##message"), "STOP-ART run the long job")
            .click("Send", exactly(kThread, "Send"))
            .waitFor("the art agent's Blender runs", [](Driver& d) { return pidsOf(d).first != 0; }, "the fake Blender's pids file", 60.0)
            .step("remember the processes", [](Driver& d) {
                const auto [a, b] = pidsOf(d);
                d.setNum("_blender", static_cast<double>(a));
                d.setNum("_child", static_cast<double>(b));
                return StepResult::done();
            })
            .frames("settle", 10)
            .check("Stop is enabled with the box empty, Send disabled, and neither moved",
                   [](Driver& d) -> std::optional<std::string> {
                       const Item* stop = d.find(byId(kThread, kStopLabel));
                       const Item* send = d.find(exactly(kThread, "Send"));
                       if (stop == nullptr || send == nullptr) {
                           return std::string("a button went away while the art agent works");
                       }
                       if (stop->disabled) {
                           return std::string("the Stop pill is disabled while the art agent works");
                       }
                       if (!send->disabled) {
                           return std::string("Send is enabled with an empty box while the art agent works");
                       }
                       if (std::abs(stop->rect.x0 - static_cast<float>(d.num("_stopX"))) > 0.5f ||
                           std::abs(send->rect.x0 - static_cast<float>(d.num("_sendX"))) > 0.5f) {
                           return std::string("a button moved when the state changed");
                       }
                       return std::nullopt;
                   })
            .type("a question meanwhile", byId(kThread, "##message"), "LIVE-HOW is it going?")
            .frames("settle", 6)
            .check("Send is enabled, Stop stays, and nothing moved",
                   [](Driver& d) -> std::optional<std::string> {
                       const Item* stop = d.find(byId(kThread, kStopLabel));
                       const Item* send = d.find(exactly(kThread, "Send"));
                       if (stop == nullptr || send == nullptr) {
                           return std::string("a button went away when words were typed");
                       }
                       if (send->disabled) {
                           return std::string("Send is disabled with words typed");
                       }
                       if (stop->disabled) {
                           return std::string("typing words disabled Stop");
                       }
                       if (std::abs(stop->rect.x0 - static_cast<float>(d.num("_stopX"))) > 0.5f ||
                           std::abs(send->rect.x0 - static_cast<float>(d.num("_sendX"))) > 0.5f) {
                           return std::string("a button moved when words were typed");
                       }
                       return std::nullopt;
                   })
            .step("remember the iterations", [](Driver& d) {
                d.setNum("_iterations", static_cast<double>(d.create()->model().log().iterations().size()));
                return StepResult::done();
            })
            .click("Send", exactly(kThread, "Send"))
            .waitFor("the orchestrator read it and answered",
                     [](Driver& d) {
                         return stateOf(d, "LIVE-HOW is it going?") == "Read" && answered(d, "The art agent is still on its long job.");
                     },
                     "the answer, while the art agent works", 20.0)
            .check("the art agent still works, nothing waits, and it is the same iteration",
                   [](Driver& d) -> std::optional<std::string> {
                       if (!alive(static_cast<long>(d.num("_blender")))) {
                           return std::string("the message ended the art agent's Blender");
                       }
                       if (!d.create()->model().composerFacts(false).taskRunning) {
                           return std::string("the answer ended the request");
                       }
                       if (!d.create()->model().waiting().empty()) {
                           return std::string("the message is still held");
                       }
                       if (d.create()->model().log().iterations().size() != static_cast<std::size_t>(d.num("_iterations"))) {
                           return std::string("the question became an iteration");
                       }
                       const Item* stop = d.find(byId(kThread, kStopLabel));
                       return stop == nullptr || stop->disabled ? std::optional<std::string>("Stop cannot be pressed") : std::nullopt;
                   })
            .capture("answered-while-an-agent-works")
            .click("Stop", byId(kThread, kStopLabel))
            .waitFor("the request is stopped",
                     [](Driver& d) { return !d.create()->model().composerFacts(false).taskRunning; },
                     "the request to end", 30.0)
            .waitFor("Blender and its child are gone",
                     [](Driver& d) { return !alive(static_cast<long>(d.num("_blender"))) && !alive(static_cast<long>(d.num("_child"))); },
                     "the art agent's processes to end", 20.0)
            .check("the iteration is stopped",
                   [](Driver& d) -> std::optional<std::string> {
                       const auto* it = d.create()->model().log().newest();
                       if (it == nullptr || ui::workspace::statusOf(*it) != ui::workspace::IterationStatus::Stopped) {
                           return std::string("the newest iteration is not Stopped");
                       }
                       if (!d.create()->model().waiting().empty()) {
                           return std::string("a message that was read came back");
                       }
                       return std::nullopt;
                   })
            .cleanup("the queued words", [](Driver& d) { d.create()->model().clearWaiting(); return StepResult::done(); })
            .cleanup("click the message box", [](Driver& d) { return d.click(byId(kThread, "##message")); })
            .cleanup("select all", [](Driver& d) { return d.key("Cmd+A"); })
            .cleanup("delete", [](Driver& d) { return d.key("Backspace"); })
            .cleanup("let go of the keyboard", [](Driver& d) { return d.key("Escape"); })
            .take());

    out.push_back(
        T("regress.message-while-orchestrator-speaks", "regress", "A message sent while the orchestrator itself is busy says Delivered, and Stop gives it back")
            .screen("Create > Conversation")
            .component("composer, thread, stop")
            .expect("a message sent during the orchestrator's own slow step says Delivered on its row, in the same request; pressing "
                    "Stop before it was read ends the request and puts the words back in the list of held messages, once, and "
                    "nothing starts by itself")
            .tag("real-input")
            .tag("regress")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .frames("settle", 6)
            .type("a slow request", byId(kThread, "##message"), "MODEL-SLOW take your time")
            .click("Send", exactly(kThread, "Send"))
            .waitFor("the orchestrator is in its slow step", [](Driver& d) { return answered(d, "Working on it."); }, "its first words", 30.0)
            .type("a message meanwhile", byId(kThread, "##message"), "and then make it blue")
            .click("Send", exactly(kThread, "Send"))
            .waitFor("the row says Delivered", [](Driver& d) { return stateOf(d, "and then make it blue") == "Delivered"; },
                     "Delivered on the message's row", 4.0)
            .capture("delivered")
            .click("Stop", byId(kThread, kStopLabel))
            .waitFor("the request is stopped", [](Driver& d) { return !d.create()->model().composerFacts(false).taskRunning; },
                     "the request to end", 20.0)
            .frames("settle", 30)
            .check("the words are held, once, and nothing started",
                   [](Driver& d) -> std::optional<std::string> {
                       const auto& waiting = d.create()->model().waiting();
                       if (waiting.size() != 1 || waiting.front() != "and then make it blue") {
                           return fmt::format("{} messages held, expected the one that was not read", waiting.size());
                       }
                       if (d.create()->model().composerFacts(false).taskRunning) {
                           return std::string("the message was sent again by itself after Stop");
                       }
                       return std::nullopt;
                   })
            .cleanup("the held words", [](Driver& d) { d.create()->model().clearWaiting(); return StepResult::done(); })
            .cleanup("let go of the keyboard", [](Driver& d) { return d.key("Escape"); })
            .take());

    const auto pausedWithWork = [](Driver& d) -> std::optional<std::string> {
        const auto* it = d.create()->model().log().newest();
        if (it == nullptr || ui::workspace::statusOf(*it) != ui::workspace::IterationStatus::Paused) {
            return std::string("the request is not paused");
        }
        if (d.engine() == nullptr || d.engine()->composition() == nullptr || d.engine()->composition()->findNode("e2e_error_marker") == nullptr) {
            return std::string("what the request made is gone");
        }
        for (const char* label : {"Resume", "Stop and keep changes", "Stop and undo the iteration"}) {
            const Item* button = d.find(exactly(kHeader, label));
            if (button == nullptr || button->disabled) {
                return fmt::format("\"{}\" cannot be pressed ({}; show {})", label, button == nullptr ? "not drawn" : "disabled",
                                   d.create()->model().composerFacts(false).showActive ? "active" : "not active");
            }
        }
        return std::nullopt;
    };
    const auto isPaused = [](Driver& d) {
        const auto* it = d.create()->model().log().newest();
        return it != nullptr && ui::workspace::statusOf(*it) == ui::workspace::IterationStatus::Paused;
    };
    const auto idle = [](Driver& d) { return !d.create()->model().composerFacts(false).taskRunning; };
    const auto hasMarker = [](Driver& d) {
        return d.engine() != nullptr && d.engine()->composition() != nullptr && d.engine()->composition()->findNode("e2e_error_marker") != nullptr;
    };
    out.push_back(
        T("regress.error-pauses", "regress", "An error part-way pauses the request; Resume goes on, undo takes it back")
            .screen("Create > Conversation")
            .component("pause banner, resume, undo")
            .expect("an error after a change says that Claude Code stopped with an error and that the work is kept, with Resume, Stop "
                    "and keep changes, and Stop and undo the iteration all enabled; undo takes the change back; the second time, "
                    "Resume goes on and the request ends Done with the change in place")
            .tag("real-input")
            .tag("regress")
            .step("project", needProject, 20.0)
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .frames("settle", 6)
            .type("a request", byId(kThread, "##message"), "ERROR-PART make the marker")
            .click("Send", exactly(kThread, "Send"))
            .waitFor("paused", isPaused, "the pause after the error", 30.0)
            .frames("settle", 10)
            .check("the work is kept and all three choices are there", pausedWithWork)
            .capture("paused-by-an-error")
            .click("Undo", exactly(kHeader, "Stop and undo the iteration"))
            .waitFor("the request ends", idle, "the request to end", 20.0)
            .check("the change is undone",
                   [hasMarker](Driver& d) { return hasMarker(d) ? std::optional<std::string>("the marker is still there") : std::nullopt; })
            .type("the request again", byId(kThread, "##message"), "ERROR-PART make the marker once more")
            .click("Send again", exactly(kThread, "Send"))
            .waitFor("paused again", isPaused, "the pause after the error", 30.0)
            .frames("settle", 10)
            .check("the work is kept again", pausedWithWork)
            .click("Resume", exactly(kHeader, "Resume"))
            .waitFor("the request ends after Resume", idle, "the request to end", 30.0)
            .check("it is Done, with the change",
                   [hasMarker](Driver& d) -> std::optional<std::string> {
                       const auto* it = d.create()->model().log().newest();
                       if (it == nullptr || ui::workspace::statusOf(*it) != ui::workspace::IterationStatus::Done) {
                           return std::string("the newest iteration is not Done");
                       }
                       if (!answered(d, "Carried on after the error.") || !hasMarker(d)) {
                           return std::string("the answer or the marker is missing");
                       }
                       return std::nullopt;
                   })
            .cleanup("let go of the keyboard", [](Driver& d) { return d.key("Escape"); })
            .step("undo it", [](Driver& d) { return d.key("Cmd+Z"); })
            .frames("settle", 10)
            .check("one undo takes the whole request back",
                   [hasMarker](Driver& d) { return hasMarker(d) ? std::optional<std::string>("the marker is still there") : std::nullopt; })
            .take());
}

} // namespace avgen::app::e2e
