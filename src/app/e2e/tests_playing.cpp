// Studio E2E: playing while the assistant works (ADR-3342). The keys are injected MIDI; the assistant is the fake, held
// on a long turn. The status bar and Perform both say the playing is kept apart, and Perform's line moves nothing.

#include "app/e2e/tests_common.hpp"

#include "app/engine.hpp"
#include "control/midi_learn.hpp"
#include "ui/studio/store.hpp"

#include <array>

namespace avgen::app::e2e {

namespace {

constexpr const char* kThread = "###create.thread";
constexpr const char* kGoLive = "###perform.golive";
constexpr const char* kPerform = "###perform.body";
constexpr const char* kApart = "not being saved while the assistant works";

std::optional<std::string> says(const std::string& line, const char* where) {
    if (line.find(kApart) == std::string::npos) {
        return std::string(where) + " says \"" + line + "\"";
    }
    return std::nullopt;
}

} // namespace

void addPlayingTests(std::vector<TestDef>& out) {
    out.push_back(
        T("regress.playing-kept-apart", "regress", "Playing while the assistant works is not saved, and Studio and Perform say so")
            .screen("Create and Perform")
            .component("status bar, Perform monitor")
            .expect("while the assistant works a played knob leaves the project's value alone; the status bar and Perform "
                    "both say the playing is not being saved")
            .tag("real-input")
            .tag("regress")
            .step("project", needProject, 20.0)
            .step("a knob on the sun", [](Driver& d) {
                control::MidiBinding knob;
                knob.scope = control::MidiScope::Project;
                knob.number = 1;
                knob.target.signal = "playing";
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
            .step("turn the knob", [](Driver& d) {
                d.engine()->control().injectMidi(std::array<std::uint8_t, 3>{0xB0, 1, 100});
                return StepResult::done();
            })
            .frames("settle", 10)
            .check("the status bar says so",
                   [](Driver& d) { return says(d.statusPlayingLine(), "the status bar"); })
            .capture("playing-apart-studio")
            .key("go live", "Cmd+Shift+L")
            .frames("the sheet", 6)
            .step("confirm", [](Driver& d) {
                return d.workspace() == "perform" ? StepResult::done("no sheet") : d.click(in(kGoLive, "Go Live"));
            })
            .waitFor("in Perform", [](Driver& d) { return d.workspace() == "perform"; }, "Perform")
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
