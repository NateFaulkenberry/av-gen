// ADR-2426 (Studio UI overhaul, Phase F, piece F-8): the Show setup page's decisions, at CPU level (no ImGui, no GPU).
//
//   * the page is reached from the Perform button's menu and the palette, is gated like Edit (a project, never inside
//     performance mode) and is not a switcher segment;
//   * devices, quality and the set list are tier X: closed while a show runs; outputs and the projection stay open,
//     because they are how an output-made show ends;
//   * opening an output or a share starts a show, and the page says so before the button is pressed;
//   * Go live reads the set list's state.

#include "ui/shell/command_table.hpp"
#include "ui/shell/workspaces.hpp"
#include "ui/workspace/show_setup_logic.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace avgen::ui;
using namespace avgen::ui::workspace;
namespace sh = avgen::ui::shell;

namespace {
SetupFacts facts() {
    SetupFacts f;
    f.projectOpen = true;
    return f;
}
} // namespace

TEST_CASE("Show setup is a page gated like Edit, left out of the switcher and the workspace shortcuts", "[ui][setup][adr2426]") {
    sh::WorkspaceContext ctx;
    CHECK_FALSE(sh::workspaceAvailability(sh::WorkspaceId::Setup, ctx).enabled);
    CHECK(sh::workspaceAvailability(sh::WorkspaceId::Setup, ctx).reason == "Open a project first");
    ctx.projectOpen = true;
    CHECK(sh::workspaceAvailability(sh::WorkspaceId::Setup, ctx).enabled);
    ctx.showActive = true; // an output is up: the page stays reachable, it is where the output closes
    CHECK(sh::workspaceAvailability(sh::WorkspaceId::Setup, ctx).enabled);
    ctx.performanceMode = true;
    CHECK_FALSE(sh::workspaceAvailability(sh::WorkspaceId::Setup, ctx).enabled);
    CHECK(sh::workspaceAvailability(sh::WorkspaceId::Setup, ctx).reason == "Leave Perform first");

    CHECK(sh::workspace(sh::WorkspaceId::Setup).kind == sh::WorkspaceKind::Page);
    CHECK(sh::workspace(sh::WorkspaceId::Setup).shortcutDigit == 0);
    CHECK_FALSE(sh::workspaceAvailability(sh::WorkspaceId::Setup, sh::WorkspaceContext{}).visible);
    // Its command exists and is live-safe: with a projection or an output running it is still the way to the page that
    // closes them. Performance mode refuses it (above).
    bool found = false;
    for (const sh::Command& c : sh::studioCommands()) {
        if (c.id == sh::cmd::kShowSetup) {
            found = true;
            CHECK(c.liveSafe);
        }
    }
    CHECK(found);
}

TEST_CASE("Leaving Perform lands back on Show setup when that is where the person went from", "[ui][setup][adr2426]") {
    sh::LandingContext ctx;
    ctx.event = sh::LandingEvent::ReturnedFromPerform;
    ctx.leftForPerform = sh::WorkspaceId::Setup;
    CHECK(sh::defaultLanding(ctx) == sh::WorkspaceId::Setup);
    ctx.leftForPerform = sh::WorkspaceId::Inspect;
    CHECK(sh::defaultLanding(ctx) == sh::WorkspaceId::Inspect);
    ctx.leftForPerform.reset();
    CHECK(sh::defaultLanding(ctx) == sh::WorkspaceId::Overview);
}

TEST_CASE("Devices, quality and the set list close during a show; outputs and the projection do not",
          "[ui][setup][adr2426]") {
    SetupFacts f = facts();
    for (const SetupSection s : {SetupSection::Devices, SetupSection::Quality, SetupSection::SetList,
                                 SetupSection::Outputs, SetupSection::Projection}) {
        CHECK(sectionState(s, f).editable);
    }
    f.showActive = true;
    f.showReasons = {"output"};
    for (const SetupSection s : {SetupSection::Devices, SetupSection::Quality, SetupSection::SetList}) {
        const SectionState st = sectionState(s, f);
        CHECK_FALSE(st.editable);
        CHECK(st.note == kShowRunningNote);
    }
    // The way out of a show the page made stays open.
    CHECK(sectionState(SetupSection::Outputs, f).editable);
    CHECK(sectionState(SetupSection::Projection, f).editable);

    SetupFacts none;
    CHECK_FALSE(sectionState(SetupSection::SetList, none).editable);
    CHECK(sectionState(SetupSection::SetList, none).note == "Open a project first.");

    SetupFacts offline = facts();
    offline.liveEditor = false;
    CHECK_FALSE(sectionState(SetupSection::Devices, offline).editable);
    CHECK_FALSE(sectionState(SetupSection::Quality, offline).editable);
    CHECK(sectionState(SetupSection::SetList, offline).editable); // the list is the machine's, live editor or not
}

TEST_CASE("The page says that opening an output starts a show, before it does", "[ui][setup][adr2426]") {
    SetupFacts f = facts();
    const std::string before = showStartsNote(f);
    CHECK(before.find("starts a show") != std::string::npos);
    CHECK(before.find("banner reads SHOW") != std::string::npos);
    CHECK(sectionState(SetupSection::Outputs, f).note == before);

    f.showActive = true;
    f.showReasons = {"output", "projection"};
    f.outputsOpen = 1;
    const std::string during = showStartsNote(f);
    CHECK(during.find("A show is running (output, projection)") != std::string::npos);
    CHECK(during.find("Close every output") != std::string::npos);
}

TEST_CASE("Go live reads the set list's state", "[ui][setup][adr2426]") {
    SetupFacts f = facts();
    GoLiveRow row = goLiveRow(f);
    CHECK(row.enabled);
    CHECK(row.summary.find("empty") != std::string::npos);

    f.setListEntries = 4;
    f.setListCold = 2;
    f.setListMissing = 1;
    row = goLiveRow(f);
    CHECK(row.enabled); // a cold or missing entry warns; it does not block
    CHECK(row.summary == "4 in the set list, 2 cold (the first cue may hitch), 1 with the file missing.");

    f.performanceMode = true;
    CHECK_FALSE(goLiveRow(f).enabled);
    CHECK(goLiveRow(f).reason == "Performance mode is already on");
    CHECK_FALSE(goLiveRow(SetupFacts{}).enabled);
    CHECK(goLiveRow(SetupFacts{}).reason == "Open a project first");
}
