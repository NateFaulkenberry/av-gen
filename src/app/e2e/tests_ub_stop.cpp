// Studio E2E: while an agent of the request works, Stop is in the composer, beside Send once words are typed; Stop stops the whole
// request, the art agent's Blender with it.

#include "app/e2e/tests_common.hpp"
#include "app/e2e/tests_ub.hpp"

#include <fmt/format.h>

#include <cmath>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <sys/types.h>

namespace avgen::app::e2e {

namespace {

constexpr const char* kThread = "###create.thread";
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

bool alive(long pid) { return pid > 0 && ::kill(static_cast<pid_t>(pid), 0) == 0; }

} // namespace

void addUiBatchStopTests(std::vector<TestDef>& out) {
    out.push_back(
        T("regress.stop-while-agent-works", "regress", "Send and the Stop pill are always in the composer, enabled when they can act; Stop stops the art agent's request")
            .screen("Create > composer")
            .component("composer buttons, stop, art agent, Blender")
            .expect("idle, Send and the Stop pill are both there, Send disabled with an empty box and Stop disabled; while the art agent "
                    "runs a long job, Stop is enabled; words typed in the box enable Send, which queues them; Stop ends the "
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
            .type("words for the next turn", byId(kThread, "##message"), "and then make it blue")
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
            .click("Send queues the words", exactly(kThread, "Send"))
            .frames("settle", 10)
            .check("the words wait for the next turn, and the art agent still works",
                   [](Driver& d) -> std::optional<std::string> {
                       if (d.create()->model().waiting().size() != 1) {
                           return fmt::format("{} messages waiting, expected 1", d.create()->model().waiting().size());
                       }
                       if (!alive(static_cast<long>(d.num("_blender")))) {
                           return std::string("Send stopped the art agent's Blender");
                       }
                       return std::nullopt;
                   })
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
                       return std::nullopt;
                   })
            .cleanup("the queued words", [](Driver& d) { d.create()->model().clearWaiting(); return StepResult::done(); })
            .cleanup("click the message box", [](Driver& d) { return d.click(byId(kThread, "##message")); })
            .cleanup("select all", [](Driver& d) { return d.key("Cmd+A"); })
            .cleanup("delete", [](Driver& d) { return d.key("Backspace"); })
            .cleanup("let go of the keyboard", [](Driver& d) { return d.key("Escape"); })
            .take());
}

} // namespace avgen::app::e2e
