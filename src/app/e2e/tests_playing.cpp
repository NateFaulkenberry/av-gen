// Studio E2E: playing while the assistant works (ADR-3342). The keys are injected MIDI; the assistant is the fake, held
// on a long turn. The played knob leaves the project's value alone, and the status bar and Perform both say so.
//
// Go Live makes the person stop the assistant (or wait for it) first, so a show is never entered with it working. What
// still reaches a show is a tool call from a connected client, which the test stands in for with `noteAgentCall`.

#include "app/e2e/tests_common.hpp"

#include "app/engine.hpp"
#include "control/midi_learn.hpp"
#include "ui/studio/store.hpp"

#include <array>
#include <memory>
#include <string>

namespace avgen::app::e2e {

namespace {

constexpr const char* kThread = "###create.thread";
constexpr const char* kGoLive = "###perform.golive";
constexpr const char* kPerform = "###perform.body";
constexpr const char* kApart = "don't change the project while the assistant works";

std::optional<std::string> says(const std::string& line, const char* where) {
    if (line.find(kApart) == std::string::npos) {
        return std::string(where) + " says \"" + line + "\"";
    }
    return std::nullopt;
}

struct Knob {
    std::string path;
    float before = 0.0f; // the project's value
};

// A parameter that holds what the knob writes.
std::string writableParameter(app::Engine& engine) {
    for (const params::IParameter* each : engine.params().ordered()) {
        if (each->componentCount() != 1 || !each->flags().serialized || each->path().starts_with("audio/") ||
            each->path().starts_with("sonic/") || each->path().starts_with("post/")) {
            continue;
        }
        params::IParameter* p = engine.params().find(each->path());
        const float was = p->baseComponent(0);
        p->setBaseComponent(0, 0.9f);
        const bool holds = p->baseComponent(0) == 0.9f;
        p->setBaseComponent(0, was);
        if (holds && was != 0.9f) {
            return p->path();
        }
    }
    return {};
}

} // namespace

void addPlayingTests(std::vector<TestDef>& out) {
    const auto state = std::make_shared<Knob>();
    out.push_back(
        T("regress.playing-kept-apart", "regress", "Playing while the assistant works is not saved, and Studio and Perform say so")
            .screen("Create and Perform")
            .component("status bar, Perform monitor")
            .expect("while the assistant works a played knob leaves the project's value alone; the status bar and Perform "
                    "both say that keys and knobs don't change the project, and only once something was played")
            .tag("real-input")
            .tag("regress")
            .step("project", needProject, 20.0)
            .step("a knob on a parameter", [state](Driver& d) {
                control::MidiBinding knob;
                knob.scope = control::MidiScope::Project;
                knob.number = 1;
                state->path = writableParameter(*d.engine());
                if (state->path.empty()) {
                    return StepResult::fail("no parameter for the knob");
                }
                state->before = d.engine()->params().find(state->path)->baseComponent(0);
                knob.target.parameter = state->path;
                knob.target.min = 0.1f;
                knob.target.max = 0.9f;
                (void)control::commitMidiLearn(d.engine()->control().map(), d.engine()->midiSceneKey(), knob,
                                               control::MidiLearnCommit::Add);
                d.engine()->control().mappingsChanged();
                return StepResult::done();
            })
            .step("go to Create", [](Driver& d) { return goToWorkspace(d, "Create", "create"); })
            .frames("settle", 6)
            .type("the request", byId(kThread, "##message"), "PLAYING-APART take your time")
            .click("Send", exactly(kThread, "Send"))
            .waitFor("the assistant is working", [](Driver& d) { return d.store().agents.writer() != nullptr; },
                     "a task holding the writer", 60.0)
            .check("nothing is said before anything is played",
                   [](Driver& d) -> std::optional<std::string> {
                       const std::string line = d.statusPlayingLine();
                       return line.empty() ? std::nullopt : std::optional("the status bar says \"" + line + "\"");
                   })
            .step("turn the knob", [](Driver& d) {
                d.engine()->control().injectMidi(std::array<std::uint8_t, 3>{0xB0, 1, 127});
                return StepResult::done();
            })
            .frames("settle", 10)
            .check("the project's value is left alone",
                   [state](Driver& d) -> std::optional<std::string> {
                       const float now = d.engine()->params().find(state->path)->baseComponent(0);
                       if (now != state->before) {
                           return state->path + " went from " + std::to_string(state->before) + " to " + std::to_string(now);
                       }
                       return std::nullopt;
                   })
            .check("the status bar says so",
                   [](Driver& d) { return says(d.statusPlayingLine(), "the status bar"); })
            .capture("playing-apart-studio")
            .key("go live", "Cmd+Shift+L")
            .frames("the sheet", 6)
            .click("stop the assistant", exactly(kGoLive, "Stop and keep"))
            .waitFor("the assistant has stopped", [](Driver& d) { return d.store().agents.writer() == nullptr; },
                     "no task holding the writer", 60.0)
            .frames("the sheet again", 6)
            .step("confirm", [](Driver& d) {
                return d.workspace() == "perform" ? StepResult::done("no sheet") : d.click(exactly(kGoLive, "Go live"));
            })
            .waitFor("in Perform", [](Driver& d) { return d.workspace() == "perform"; }, "Perform")
            .step("a tool call reaches the show", [](Driver& d) {
                d.engine()->noteAgentCall();
                return StepResult::done();
            })
            .frames("the playing is kept apart again", 4)
            .step("turn the knob again", [](Driver& d) {
                d.engine()->control().injectMidi(std::array<std::uint8_t, 3>{0xB0, 1, 100});
                return StepResult::done();
            })
            .frames("settle", 20)
            .check("Perform says so too",
                   [](Driver& d) { return says(d.performPlayingLine(), "Perform"); })
            .capture("playing-apart-perform")
            .cleanup("leave", [](Driver& d) {
                return d.workspace() == "perform" ? d.click(in(kPerform, "Leave Perform")) : StepResult::done();
            })
            .take());
}

} // namespace avgen::app::e2e
