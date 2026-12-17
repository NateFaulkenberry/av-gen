// ADR-2204: the view domain (view.get_state, view.set_mode) on a fake ViewHost: the refusal while an audience
// watches (A8a), unavailable on a host with no viewport (A8c), override checking, and never touching the project.

#include "api/session.hpp"
#include "api/show_state.hpp"
#include "api/view_host.hpp"
#include "app/engine.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>

using namespace avgen;
using nlohmann::json;

namespace {

// What Studio's Application does, without a renderer: two declarations, the mode and the overrides it was given.
class FakeView final : public api::ViewHost {
public:
    [[nodiscard]] api::ViewState viewState() const override {
        api::ViewState s;
        s.mode = mode;
        s.reason = reason;
        s.present = {"clouds"};
        s.hidden = hidden;
        s.declared = {
            {"clouds", "Clouds", rendering::DraftTreatment::Reduced, "flat layer",
             static_cast<std::uint8_t>(rendering::draftBit(rendering::DraftTreatment::Full) |
                                       rendering::draftBit(rendering::DraftTreatment::Reduced) |
                                       rendering::draftBit(rendering::DraftTreatment::StandIn) |
                                       (hideable ? rendering::draftBit(rendering::DraftTreatment::Hidden) : 0))},
            {"shadows", "Shadows", rendering::DraftTreatment::Reduced, "",
             static_cast<std::uint8_t>(rendering::draftBit(rendering::DraftTreatment::Full) |
                                       rendering::draftBit(rendering::DraftTreatment::Reduced))}};
        if (mode == rendering::ViewMode::Draft) {
            s.features.push_back({"clouds", "Clouds", rendering::DraftTreatment::Reduced, "", ""});
        }
        return s;
    }
    [[nodiscard]] std::optional<ai::ToolError> setViewMode(const api::ViewRequest& r) override {
        ++applied;
        mode = r.mode;
        overrides = r.features;
        hidden = r.hidden;
        reason = r.mode == rendering::ViewMode::Draft ? api::ViewReason::Requested : api::ViewReason::None;
        return std::nullopt;
    }
    [[nodiscard]] std::optional<api::ViewportPose> viewportCamera() const override { return std::nullopt; }

    rendering::ViewMode mode = rendering::ViewMode::Full;
    api::ViewReason reason = api::ViewReason::None;
    std::vector<std::pair<std::string, rendering::DraftTreatment>> overrides;
    std::vector<std::string> hidden;
    bool hideable = false;
    int applied = 0;
};

std::unique_ptr<api::Session> makeSession(api::Host& host) {
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    auto s = api::Session::create(std::move(o), host);
    REQUIRE(s.has_value());
    (*s)->pump();
    return std::move(*s);
}

std::string code(const api::CallResult& r) { return r.error ? ai::toolErrorCodeName(r.error->code) : "none"; }

} // namespace

TEST_CASE("view.set_mode: Draft is refused while an output, a share or performance mode is open; Full always "
          "accepted (A8a)",
          "[api][view][adr2204]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    FakeView view;
    host.setViewHost(&view);
    api::ShowFacts facts{};
    host.setShowState([&] { return api::showStateFor(facts); });
    auto s = makeSession(host);
    const app::ProjectRevisions before = engine.revisions();

    // no audience: Draft is accepted, reported, and the project is untouched
    auto r = s->call("view.set_mode", json{{"mode", "draft"}});
    REQUIRE(r.success);
    CHECK(r.result.at("mode") == "draft");
    CHECK(r.result.at("reason") == "requested");
    CHECK(r.result.at("features").size() == 1);
    CHECK(r.result.at("declared").size() == 2);
    CHECK(view.applied == 1);
    CHECK(engine.revisions() == before);

    for (const api::ShowFacts show : {api::ShowFacts{.outputsOpen = 1}, api::ShowFacts{.shareOpen = true}}) {
        facts = show;
        view.mode = rendering::ViewMode::Full;
        const int applied = view.applied;
        r = s->call("view.set_mode", json{{"mode", "draft"}});
        CHECK(code(r) == "FAILED_PRECONDITION");
        REQUIRE(r.error);
        CHECK(r.error->details.at("field") == "show");
        CHECK(view.applied == applied); // refused before the host was asked
        // Full is always accepted
        r = s->call("view.set_mode", json{{"mode", "full"}});
        CHECK(r.success);
        CHECK(r.result.at("mode") == "full");
    }
    // performance mode (ADR-2176) is an audience too
    facts = {};
    host.setPerformanceMode(true);
    r = s->call("view.set_mode", json{{"mode", "draft"}});
    CHECK(code(r) == "FAILED_PRECONDITION");
    REQUIRE(r.error);
    CHECK(r.error->details.at("reasons") == json::array({"performance"}));
    host.setPerformanceMode(false);
    CHECK(engine.revisions() == before);
}

TEST_CASE("view.set_mode checks each override against the declarations, and passes good ones on",
          "[api][view][adr2204]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    FakeView view;
    host.setViewHost(&view);
    auto s = makeSession(host);
    auto r = s->call("view.set_mode", json{{"mode", "draft"}, {"features", {{"nosuch", "hidden"}}}});
    CHECK(code(r) == "INVALID_ARGUMENTS");
    REQUIRE(r.error);
    CHECK(r.error->details.at("field") == "features.nosuch");
    r = s->call("view.set_mode", json{{"mode", "draft"}, {"features", {{"shadows", "standin"}}}});
    CHECK(code(r) == "INVALID_ARGUMENTS");
    CHECK(view.applied == 0);
    r = s->call("view.set_mode", json{{"mode", "draft"}, {"features", {{"clouds", "standin"}}}});
    REQUIRE(r.success);
    REQUIRE(view.overrides.size() == 1);
    CHECK(view.overrides[0].first == "clouds");
    CHECK(view.overrides[0].second == rendering::DraftTreatment::StandIn);

    const auto state = s->call("view.get_state", json::object());
    REQUIRE(state.success);
    CHECK(state.result.at("mode") == "draft");
    CHECK(state.result.at("available") == json::array({"full", "draft"}));
}

TEST_CASE("view.set_mode hidden: layers off for looking, checked against the declarations, refused for an audience",
          "[api][view][layers][adr2941]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    FakeView view;
    host.setViewHost(&view);
    api::ShowFacts facts{};
    host.setShowState([&] { return api::showStateFor(facts); });
    auto s = makeSession(host);
    const app::ProjectRevisions before = engine.revisions();

    // a feature that does not implement Hidden, and one nobody declared, are refused before the host is asked
    auto r = s->call("view.set_mode", json{{"mode", "full"}, {"hidden", {"clouds"}}});
    CHECK(code(r) == "INVALID_ARGUMENTS");
    REQUIRE(r.error);
    CHECK(r.error->details.at("field") == "hidden");
    r = s->call("view.set_mode", json{{"mode", "full"}, {"hidden", {"nosuch"}}});
    CHECK(code(r) == "INVALID_ARGUMENTS");
    CHECK(view.applied == 0);

    // one that does is hidden in the Full view, reported with what the scene has, and the project is untouched
    view.hideable = true;
    r = s->call("view.set_mode", json{{"mode", "full"}, {"hidden", {"clouds"}}});
    REQUIRE(r.success);
    CHECK(view.hidden == std::vector<std::string>{"clouds"});
    CHECK(r.result.at("mode") == "full");
    CHECK(r.result.at("hidden") == json::array({"clouds"}));
    CHECK(r.result.at("present") == json::array({"clouds"}));
    CHECK(engine.revisions() == before);

    // an empty list shows everything again
    r = s->call("view.set_mode", json{{"mode", "full"}, {"hidden", json::array()}});
    REQUIRE(r.success);
    CHECK(view.hidden.empty());

    // an audience sees the final picture: hiding is refused, showing everything is not
    facts = api::ShowFacts{.outputsOpen = 1};
    const int applied = view.applied;
    r = s->call("view.set_mode", json{{"mode", "full"}, {"hidden", {"clouds"}}});
    CHECK(code(r) == "FAILED_PRECONDITION");
    CHECK(view.applied == applied);
    r = s->call("view.set_mode", json{{"mode", "full"}, {"hidden", json::array()}});
    CHECK(r.success);
}

TEST_CASE("view.* are unavailable on a host with no viewport, and say why (A8c)", "[api][view][adr2204]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine); // no ViewHost, as avgen serve / call / mcp
    auto s = makeSession(host);
    const auto info = s->call("session.info", json{{"tools", {"view.get_state", "view.set_mode"}}});
    REQUIRE(info.success);
    for (const json& d : info.result.at("toolDetail")) {
        CHECK(d.at("supported") == true);
        CHECK(d.at("available") == false);
        CHECK(d.at("unavailableReason") == "this host has no viewport");
    }
    const auto r = s->call("view.get_state", json::object());
    CHECK(code(r) == "UNAVAILABLE");
}

TEST_CASE("the forced-Full reason follows the show's first reason", "[api][view][adr2204]") {
    CHECK(api::forcedViewReason(api::showStateFor({})) == api::ViewReason::None);
    CHECK(api::forcedViewReason(api::showStateFor({.outputsOpen = 2})) == api::ViewReason::OutputOpen);
    CHECK(api::forcedViewReason(api::showStateFor({.shareOpen = true})) == api::ViewReason::ShareOpen);
    CHECK_FALSE(api::viewModeRefusal(api::showStateFor({.outputsOpen = 1}), rendering::ViewMode::Full).has_value());
    CHECK(api::viewModeRefusal(api::showStateFor({.outputsOpen = 1}), rendering::ViewMode::Draft).has_value());
    CHECK(std::string(api::viewReasonName(api::ViewReason::OutputOpen)) == "output open");
}
