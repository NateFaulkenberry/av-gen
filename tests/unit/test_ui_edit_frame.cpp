// ADR-2410 (Phase E, E-2): the Edit workspace frame's ImGui-free logic -- the transport strip's text and seeks -- and the
// frame's wiring against the registry (Edit is a Primary-viewport workspace and hosts no legacy panel).

#include "ui/edit/transport_logic.hpp"
#include "ui/shell/workspaces.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

using namespace avgen::ui;
using Catch::Matchers::WithinAbs;

TEST_CASE("The transport strip reads time as minutes, seconds and hundredths", "[ui][edit][transport]") {
    CHECK(edit::clockText(0.0) == "0:00.00");
    CHECK(edit::clockText(42.1) == "0:42.10");
    CHECK(edit::clockText(231.0) == "3:51.00");
    CHECK(edit::clockText(3723.5) == "1:02:03.50");
    CHECK(edit::clockText(-4.0) == "0:00.00");
    edit::TransportFacts f;
    f.position = 42.1;
    CHECK(edit::positionText(f) == "0:42.10"); // no stated length: no slash
    f.duration = 231.0;
    CHECK(edit::positionText(f) == "0:42.10 / 3:51.00");
}

TEST_CASE("A scrub bar maps its width onto the piece and back", "[ui][edit][transport]") {
    CHECK_THAT(edit::scrubSeconds(0.5, 200.0), WithinAbs(100.0, 1e-9));
    CHECK_THAT(edit::scrubSeconds(-0.2, 200.0), WithinAbs(0.0, 1e-9));
    CHECK_THAT(edit::scrubSeconds(1.7, 200.0), WithinAbs(200.0, 1e-9));
    CHECK_THAT(edit::scrubSeconds(0.5, 0.0), WithinAbs(0.0, 1e-9)); // no length: nowhere to go
    CHECK_THAT(edit::scrubFraction(50.0, 200.0), WithinAbs(0.25, 1e-9));
    CHECK_THAT(edit::scrubFraction(500.0, 200.0), WithinAbs(1.0, 1e-9));
    CHECK_THAT(edit::scrubFraction(5.0, 0.0), WithinAbs(0.0, 1e-9));
}

TEST_CASE("A step moves one frame and stays inside the piece", "[ui][edit][transport]") {
    CHECK_THAT(edit::stepTarget(1.0, 1, 30.0, 10.0), WithinAbs(1.0 + 1.0 / 30.0, 1e-9));
    CHECK_THAT(edit::stepTarget(1.0, -1, 30.0, 10.0), WithinAbs(1.0 - 1.0 / 30.0, 1e-9));
    CHECK_THAT(edit::stepTarget(0.0, -1, 30.0, 10.0), WithinAbs(0.0, 1e-9));
    CHECK_THAT(edit::stepTarget(10.0, 1, 30.0, 10.0), WithinAbs(10.0, 1e-9));
    CHECK_THAT(edit::stepTarget(50.0, 1, 30.0, 0.0), WithinAbs(50.0 + 1.0 / 30.0, 1e-9)); // no length: only below zero is clamped
}

TEST_CASE("Rates read as a musician would say them", "[ui][edit][transport]") {
    CHECK(edit::rateLabel(1.0) == "1x");
    CHECK(edit::rateLabel(2.0) == "2x");
    CHECK(edit::rateLabel(0.5) == "0.5x");
    CHECK(edit::rateLabel(0.25) == "0.25x");
    CHECK(edit::kRates.size() == 5);
}

TEST_CASE("A drag on the scrub bar sends one seek at a time and the newest wins", "[ui][edit][transport]") {
    edit::SeekCoalescer c;
    CHECK_FALSE(c.next(false).has_value()); // nothing wanted
    c.want(10.0);
    c.want(12.0);
    c.want(13.5);
    CHECK(c.pending());
    CHECK_FALSE(c.next(true).has_value()); // one is in flight: nothing is queued behind it
    CHECK(c.pending());
    const auto first = c.next(false);
    REQUIRE(first.has_value());
    CHECK_THAT(*first, WithinAbs(13.5, 1e-9)); // the older wishes were dropped, not sent
    CHECK_FALSE(c.pending());
    c.want(14.0);
    c.clear();
    CHECK_FALSE(c.next(false).has_value());
}

TEST_CASE("Inspect is a Primary-viewport workspace with its own dock tree", "[ui][edit][shell]") {
    const shell::WorkspaceDef& w = shell::workspace(shell::WorkspaceId::Inspect);
    CHECK(w.viewport == shell::ViewportRole::Primary);
    CHECK(w.dockspace == "ws/inspect-2");
    // A new panel and a legacy panel for the same domain never share a workspace: Inspect hosts none.
    CHECK(shell::legacyPanelsIn(shell::WorkspaceId::Inspect).empty());
}
