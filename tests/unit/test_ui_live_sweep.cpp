// ADR-2446 (Studio UI overhaul, Phase F, piece F-11): the live sweep's judgement, and the sweep's CPU half run over the real
// command table and the real catalogue (the in-app arm, `--ui-script golive`, runs the same judgement against a live show).

#include "ui/session/availability.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/shell/command_table.hpp"
#include "ui/shell/commands.hpp"
#include "ui/studio/live_sweep.hpp"

#include <catch2/catch_test_macros.hpp>

#include <set>
#include <string>

using namespace avgen;
namespace us = avgen::ui::session;
namespace sh = avgen::ui::shell;
namespace st = avgen::ui::studio;
using st::SweepVerdict;

namespace {

sh::Command command(const char* id, bool liveSafe) {
    sh::Command c;
    c.id = id;
    c.label = id;
    c.liveSafe = liveSafe;
    c.run = [] {};
    return c;
}

} // namespace

TEST_CASE("F-11: a change of any kind to the project, the history or the jobs is named", "[ui][perform][f11][adr2446]") {
    st::SweepFingerprint a;
    CHECK(st::describeChange(a, a).empty());
    st::SweepFingerprint b = a;
    b.projectRevision = 1;
    CHECK(st::describeChange(a, b).find("project revision") != std::string::npos);
    b = a;
    b.sceneRevision = 4;
    CHECK(st::describeChange(a, b).find("scene revision") != std::string::npos);
    b = a;
    b.dirty = true;
    CHECK(st::describeChange(a, b).find("unsaved") != std::string::npos);
    b = a;
    b.undoSize = 1;
    CHECK(st::describeChange(a, b).find("history") != std::string::npos);
    b = a;
    b.historyState = 9;
    CHECK(st::describeChange(a, b).find("history") != std::string::npos);
    b = a;
    b.jobRecords = 1;
    CHECK(st::describeChange(a, b).find("job") != std::string::npos);
    b = a;
    b.jobsListed = 1;
    CHECK(st::describeChange(a, b).find("job") != std::string::npos);
}

TEST_CASE("F-11: a command is refused with a reason, or it is show-safe and nothing moved; nothing else passes",
          "[ui][perform][f11][adr2446]") {
    const st::SweepFingerprint same;
    st::SweepFingerprint moved = same;
    moved.undoSize = 3;
    const us::Gate busy{us::GateState::Busy, "Not during a show", "Waits for the show to stop"};

    // Refused, with its reason.
    CHECK(st::judgeCommand(command("a", false), busy, false, same, same).verdict == SweepVerdict::Refused);
    // Refused with no reason is a failure: the person sees a dead control.
    CHECK(st::judgeCommand(command("a", false), us::Gate{us::GateState::Disabled, "", ""}, false, same, same).verdict ==
          SweepVerdict::Failed);
    // A live-safe command that ran and left everything alone is show-safe.
    CHECK(st::judgeCommand(command("b", true), us::Gate::ok(), true, same, same).verdict == SweepVerdict::ShowSafe);
    // A live-safe command that ran and moved the history is a failure naming the change.
    const st::SweepJudgement edited = st::judgeCommand(command("b", true), us::Gate::ok(), true, same, moved);
    CHECK(edited.verdict == SweepVerdict::Failed);
    CHECK(edited.why.find("history") != std::string::npos);
    // A command that is not live-safe must never run during a show.
    CHECK(st::judgeCommand(command("c", false), us::Gate::ok(), true, same, same).verdict == SweepVerdict::Failed);
}

TEST_CASE("F-11: a held tool must be refused by its gate; a call that goes through is a failure",
          "[ui][perform][f11][adr2446]") {
    const us::ToolId& held = us::tool::parameter_set; // Paused
    const us::ToolId& safe = us::tool::scene_get_summary;
    REQUIRE(held.tierFor() != us::LiveTier::Safe);
    REQUIRE(safe.tierFor() == us::LiveTier::Safe);
    CHECK(st::judgeToolGate(held, us::Gate::ok()).verdict == SweepVerdict::Failed);
    CHECK(st::judgeToolGate(held, us::Gate{us::GateState::Busy, "Not during a show: x", ""}).verdict == SweepVerdict::Refused);
    CHECK(st::judgeToolGate(held, us::Gate{us::GateState::Busy, "", ""}).verdict == SweepVerdict::Failed);
    CHECK(st::judgeToolGate(safe, us::Gate::ok()).verdict == SweepVerdict::ShowSafe);

    st::SweepReport report;
    report.addCall(st::judgeToolCall(held, true, false), false, true);
    CHECK_FALSE(report.ok());
    st::SweepReport clean;
    clean.addCall(st::judgeToolCall(held, false, true), true, false);
    clean.addCall(st::judgeToolCall(held, false, false), false, false);
    CHECK(clean.ok());
    CHECK(clean.callsBusy == 1);
    CHECK(clean.callsOther == 1);
}

TEST_CASE("F-11: over the real command table, a show runs only the live-safe commands, and only with their own gates open",
          "[ui][perform][f11][adr2446]") {
    sh::CommandRegistry registry;
    REQUIRE(sh::registerStudioCommands(registry));
    REQUIRE(registry.size() > 40);
    std::set<std::string> ran;
    for (const sh::Command* c : registry.all()) {
        const std::string id = c->id;
        registry.rebind(id, [&ran, id] { ran.insert(id); });
    }
    sh::GateContext ctx;
    ctx.showActive = true;

    st::SweepReport report;
    const st::SweepFingerprint same;
    for (const sh::Command* c : registry.all()) {
        const std::size_t before = ran.size();
        const us::Gate gate = registry.invoke(c->id, ctx);
        const bool didRun = ran.size() != before;
        CHECK(didRun == gate.enabled());
        report.add(st::judgeCommand(*c, gate, didRun, same, same), false);
    }
    INFO(report.summary());
    for (const std::string& f : report.failures) {
        INFO(f);
    }
    CHECK(report.ok());
    CHECK(report.commands == registry.size());
    CHECK(report.refused > 0);
    // Every command that ran is live-safe.
    for (const std::string& id : ran) {
        INFO(id);
        CHECK(registry.find(id)->liveSafe);
    }
    // Advanced and the file, edit and camera commands are refused.
    CHECK_FALSE(ran.contains("workspace.advanced"));
    CHECK_FALSE(ran.contains("file.save_project"));
    CHECK_FALSE(ran.contains("edit.undo"));
    CHECK_FALSE(ran.contains("camera.enable_director"));
}

TEST_CASE("F-11: over the whole catalogue, a show refuses every tool whose tier is not Safe; a values gesture stays open",
          "[ui][perform][f11][adr2446]") {
    std::set<std::string, std::less<>> supported;
    for (const us::ToolId& t : us::tool::kAll) {
        supported.insert(std::string(t.name));
    }
    us::AvailabilityCache cache(supported);
    us::SessionInfoView info;
    info.project.state = "open";
    info.show.active = true;
    REQUIRE(cache.refresh(info, 1));

    st::SweepReport report;
    for (const us::ToolId& t : us::tool::kAll) {
        report.add(st::judgeToolGate(t, cache.gate(t)), true);
    }
    for (const std::string& f : report.failures) {
        INFO(f);
    }
    CHECK(report.ok());
    CHECK(report.tools == us::tool::kAll.size());
    CHECK(report.toolsHeld > 40);
    CHECK(cache.gate(us::tool::transaction_begin, "values").enabled());
    CHECK_FALSE(cache.gate(us::tool::transaction_begin, "document").enabled());
    // With no show nothing is held for the show's sake.
    info.show.active = false;
    REQUIRE(cache.refresh(info, 2));
    CHECK(cache.gate(us::tool::parameter_set).enabled());
}
