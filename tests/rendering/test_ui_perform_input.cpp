// Perform's page, drawn by Dear ImGui with no window and no device, and clicked (ADR-3343).

#include "rendering/imgui_errors.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "app/live_mode.hpp"
#include "core/time.hpp"
#include "ui/theme.hpp"
#include "ui/e2e/item_registry.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/perform_rides.hpp"
#include "ui/studio/performer_controls.hpp"
#include "ui/workspace/perform_workspace.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>
#include <nlohmann/json.hpp>
#include <implot.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace avgen;
namespace st = avgen::ui::studio;
namespace us = avgen::ui::session;

// ---- the projection button in Perform (ADR-3343) --------------------------------------------------------------------

namespace {

// Perform on its own: an engine with no window and no device, ImGui with no renderer.
struct Page {
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    st::StudioStore store;
    app::PerformController controller{host, store};
    st::EnginePerformerPort port{engine};
    std::unique_ptr<api::Session> session;
    std::optional<us::SessionClient> client;
    ImGuiContext* ctx = nullptr;
    std::optional<ui::workspace::PerformWorkspace> perform;
    bool sheets = false; // the Go-live sheet, which the app draws beside the workspace

    Page() {
        auto made = api::Session::create(api::SessionOptions{}, host);
        REQUIRE(made.has_value());
        session = std::move(*made);
        client.emplace(*session);
        ctx = ImGui::CreateContext();
        testui::failOnImGuiErrors();
        ImPlot::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1280.0f, 720.0f);
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        ui::applyTheme(app::AppearanceTheme::Dark);
        REQUIRE(ui::kit::loadFonts());
        perform.emplace(*client, store, controller, port);
    }
    ~Page() {
        perform.reset();
        ImPlot::DestroyContext();
        ImGui::DestroyContext(ctx);
    }
    void frame() {
        session->pump();
        client->beginFrame();
        ImGuiIO& io = ImGui::GetIO();
        io.DeltaTime = 1.0f / 60.0f;
        perform->update(st::Clock::now(), 1.0 / 60.0);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(io.DisplaySize);
        perform->draw(0);
        if (sheets) {
            perform->drawSheets();
        }
        ImGui::Render();
        for (ImTextureData* t : ImGui::GetPlatformIO().Textures) {
            if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates) {
                t->SetTexID(static_cast<ImTextureID>(1));
                t->SetStatus(ImTextureStatus_OK);
            } else if (t->Status == ImTextureStatus_WantDestroy) {
                t->SetTexID(ImTextureID_Invalid);
                t->SetStatus(ImTextureStatus_Destroyed);
            }
        }
    }
    // Where a button of the top bar is, found by pointing along it.
    std::optional<ImVec2> find(const char* id) {
        ImGuiIO& io = ImGui::GetIO();
        for (float y = 8.0f; y < 60.0f; y += 6.0f) {
            for (float x = 0.0f; x < io.DisplaySize.x; x += 12.0f) {
                io.AddMousePosEvent(x, y);
                frame();
                const ImGuiWindow* over = ctx->HoveredWindow;
                if (over != nullptr && ctx->HoveredIdPreviousFrame != 0 &&
                    ctx->HoveredIdPreviousFrame == const_cast<ImGuiWindow*>(over)->GetID(id)) {
                    return ImVec2(x, y);
                }
            }
        }
        return std::nullopt;
    }
    // Where a control beside the picture is, by the ids it is under; the whole page is pointed at.
    std::optional<ImVec2> findControl(const std::vector<std::string>& under, const char* id) {
        ImGuiIO& io = ImGui::GetIO();
        for (float y = 60.0f; y < io.DisplaySize.y; y += 8.0f) {
            for (float x = io.DisplaySize.x * 0.5f; x < io.DisplaySize.x; x += 14.0f) {
                io.AddMousePosEvent(x, y);
                frame();
                const ImGuiWindow* over = ctx->HoveredWindow;
                if (over == nullptr || ctx->HoveredId == 0) {
                    continue;
                }
                ImGuiID seed = over->ID;
                for (const std::string& u : under) {
                    if (u[0] == '#') { // a number
                        const int n = std::stoi(u.substr(1));
                        seed = ImHashData(&n, sizeof(n), seed);
                    } else {
                        seed = ImHashStr(u.c_str(), 0, seed);
                    }
                }
                if (ctx->HoveredId == ImHashStr(id, 0, seed)) {
                    return ImVec2(x, y);
                }
            }
        }
        return std::nullopt;
    }
    void click(ImVec2 at) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(at.x, at.y);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frame();
        frame();
    }
};

} // namespace

TEST_CASE("Perform stops the projection on a plain click", "[ui][perform][projection]") {
    Page page;
    bool projecting = true;
    int starts = 0;
    int stops = 0;
    auto& perform = *page.perform;
    std::vector<ImVec2> rooms;
    perform.host.liveRoom = [&](float w, float h) { rooms.emplace_back(w, h); };
    perform.host.projecting = [&] { return projecting; };
    perform.host.startProjection = [&] { ++starts; projecting = true; };
    perform.host.stopProjection = [&] { ++stops; projecting = false; };

    page.frame();
    page.frame();

    // no picture here, but the show is still asked to be drawn every frame, at one size
    rooms.clear();
    page.frame();
    page.frame();
    REQUIRE(rooms.size() == 2);
    CHECK(rooms[0].x > 500.0f);
    CHECK(rooms[0].y > 200.0f);
    CHECK(rooms[1].x == rooms[0].x);
    CHECK(rooms[1].y == rooms[0].y);

    // ADR-3343: the room under a monitor of one shape, whatever this page looks like: the projected picture keeps its size.
    for (const auto& [window, room] : {std::pair{ImVec2(1440.0f, 900.0f), ImVec2(952.0f, 442.0f)}, std::pair{ImVec2(1920.0f, 1080.0f), ImVec2(1432.0f, 622.0f)},
                                       std::pair{ImVec2(1280.0f, 720.0f), ImVec2(822.0f, 262.0f)}}) {
        ImGui::GetIO().DisplaySize = window;
        page.frame();
        CHECK(rooms.back().x == room.x);
        CHECK(rooms.back().y == room.y);
    }

    const std::optional<ImVec2> button = page.find("Stop projection##projection");
    REQUIRE(button.has_value());

    page.click(*button);
    CHECK(stops == 1);
    CHECK_FALSE(projecting);
    CHECK(starts == 0); // the release that stopped it does not press the Start in its place

    page.click(*button); // and Start is still a click
    CHECK(starts == 1);
    CHECK(projecting);
}

TEST_CASE("Perform's Record button starts and stops with a click, and says when it cannot", "[ui][perform][take]") {
    Page page;
    ui::workspace::RecordFacts facts;
    int presses = 0;
    page.perform->host.recordFacts = [&] { return facts; };
    page.perform->host.toggleRecord = [&] {
        ++presses;
        facts.recording = !facts.recording;
    };
    page.frame();
    page.frame();
    const std::optional<ImVec2> button = page.find("###perform.record");
    REQUIRE(button.has_value());

    page.click(*button);
    CHECK(presses == 1);
    CHECK(facts.recording);
    page.click(*button); // the same place stops it, on one click
    CHECK(presses == 2);
    CHECK_FALSE(facts.recording);

    facts.refusal = "Save the project first";
    page.frame();
    page.click(*button);
    CHECK(presses == 2);
}

// ---- the Takes button ------------------------------------------------------------------------------------------------

namespace {

// Perform during a show, with a list of takes and everything around it counted.
struct ShowPage : Page {
    ui::workspace::RecordFacts facts;
    ui::workspace::TakesView list;
    int records = 0;
    int projection = 0; // starts and stops
    std::string refusal;
    std::string said;
    std::vector<std::string> done; // what the list was used for, in order

    ShowPage() {
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard; // as Studio runs it
        store.session.project.state = "open";
        (void)store.setWorkspace(ui::shell::WorkspaceId::Setup);
        list.rows = {{"first", "4:12", "", false, false, true}};
        auto& h = perform->host;
        h.recordFacts = [this] { return facts; };
        h.toggleRecord = [this] {
            ++records;
            facts.recording = !facts.recording;
        };
        h.projecting = [] { return true; };
        h.startProjection = h.stopProjection = [this] { ++projection; };
        h.land = [](const ui::shell::LandingContext&) { return ui::shell::WorkspaceId::Setup; };
        h.takes.takes = [this] { return list; };
        h.takes.renameTake = [this](const std::string& name, const std::string& to) {
            done.push_back("rename " + name + " " + to);
            return std::string();
        };
        h.takes.trashTake = [this](const std::string& name) {
            done.push_back("delete " + name);
            return std::string();
        };
        h.takes.playTake = [this](const std::string& name) {
            done.push_back((controller.active() ? "play in the show " : "play ") + name);
            return std::string();
        };
        h.takes.renderTake = [this](const std::string& name) {
            done.push_back((controller.active() ? "render in the show " : "render ") + name);
        };
        h.playRefusal = [this] { return refusal; };
        h.say = [this](const std::string& why) { said = why; };
        (void)controller.enter();
        REQUIRE(store.setWorkspace(ui::shell::WorkspaceId::Perform));
        for (int i = 0; i < 4; ++i) {
            frame();
        }
        REQUIRE(showing());
    }
    bool showing() const {
        return controller.active() && perform->live() && store.workspace.current == ui::shell::WorkspaceId::Perform;
    }
    bool open() const { return !ctx->OpenPopupStack.empty(); }
    // By its label, the part after "###" when it has one, wherever it is.
    std::optional<ImVec2> look(const std::string& id) {
        auto& items = ui::e2e::ItemRegistry::get();
        items.enable(true);
        frame();
        frame();
        ui::e2e::Query q;
        q.fullLabel = true;
        const std::size_t name = id.find("###");
        q.label = name == std::string::npos ? id : id.substr(name);
        const ui::e2e::Item* item = items.find(q);
        const auto at = item != nullptr ? std::optional(item->centre()) : std::nullopt;
        items.enable(false);
        return at;
    }
    void press(const std::string& id) {
        INFO(id);
        const auto at = look(id);
        REQUIRE(at.has_value());
        click(*at);
        frame();
        frame();
    }
    void key(ImGuiKey k) {
        ImGui::GetIO().AddKeyEvent(k, true);
        frame();
        ImGui::GetIO().AddKeyEvent(k, false);
        frame();
        frame();
    }
};

} // namespace

TEST_CASE("Opening and closing the takes during a show changes nothing", "[ui][perform][takes][real-input]") {
    ShowPage page;
    REQUIRE(page.engine.play().has_value());
    page.frame();
    const bool playing = page.engine.isPlaying();
    const std::optional<ImVec2> leave = page.find("Leave Perform");
    const std::optional<ImVec2> button = page.find("Takes###perform.takes");
    REQUIRE(leave.has_value());
    REQUIRE(button.has_value());

    page.click(*button);
    CHECK(page.open());
    CHECK(page.look("Play###take.play.first").has_value());
    SECTION("Escape") { page.key(ImGuiKey_Escape); }
    SECTION("a click outside presses nothing there") { page.click(*leave); }
    SECTION("the button again") { page.click(*button); }
    page.frame();
    CHECK_FALSE(page.open());

    CHECK(page.showing());
    CHECK(page.engine.isPlaying() == playing);
    CHECK(page.records == 0);
    CHECK(page.projection == 0);
    CHECK(page.done.empty());
    CHECK_FALSE(page.perform->questionOpen());
}

TEST_CASE("The takes cannot be opened while one is recorded, and an open list closes", "[ui][perform][takes][real-input]") {
    ShowPage page;
    const std::optional<ImVec2> button = page.look("Takes###perform.takes");
    REQUIRE(button.has_value());
    SECTION("already recording") {
        page.facts.recording = true;
        page.frame();
        page.click(*button);
    }
    SECTION("recording starts with the list open, from the keyboard or a pad") {
        page.click(*button);
        REQUIRE(page.open());
        page.facts.recording = true;
        page.frame();
    }
    page.frame();
    CHECK_FALSE(page.open());
    CHECK(page.facts.recording);
    CHECK(page.records == 0);

    page.facts.recording = false; // and back, in the same place
    page.frame();
    page.click(*button);
    CHECK(page.open());
}

TEST_CASE("Play and Render leave Perform first", "[ui][perform][takes][real-input]") {
    ShowPage page;
    page.press("Takes###perform.takes");
    SECTION("Play") {
        page.press("Play###take.play.first");
        CHECK(page.done == std::vector<std::string>{"play first"});
    }
    SECTION("Render") {
        page.press("Render...###take.render.first");
        CHECK(page.done == std::vector<std::string>{"render first"});
    }
    CHECK_FALSE(page.controller.active());
    CHECK_FALSE(page.open());
}

TEST_CASE("Play waits for the show's own question", "[ui][perform][takes][real-input]") {
    ShowPage page;
    st::PerformerControls controls(page.port);
    REQUIRE(controls.setNormalized(st::PerformerControl::Gain, 0.9)); // a ride: leaving asks what to do with it
    page.press("Takes###perform.takes");
    page.press("Play###take.play.first");
    CHECK_FALSE(page.controller.active());
    REQUIRE(page.perform->questionOpen());
    CHECK(page.done.empty());
    page.perform->putRidesBack();
    page.frame();
    CHECK(page.done == std::vector<std::string>{"play first"});
}

TEST_CASE("A take that cannot be played now does not cost the show", "[ui][perform][takes][real-input]") {
    ShowPage page;
    page.refusal = "Wait for the request to finish";
    page.press("Takes###perform.takes");
    page.press("Play###take.play.first");
    CHECK(page.showing());
    CHECK(page.open());
    CHECK(page.done.empty());
}

TEST_CASE("Rename and Delete work over Perform", "[ui][perform][takes][real-input]") {
    ShowPage page;
    page.press("Takes###perform.takes");
    SECTION("Rename; Escape while typing leaves the name and the list") {
        page.press("Rename###take.rename.first");
        ImGui::GetIO().AddInputCharactersUTF8("no");
        page.frame();
        page.key(ImGuiKey_Escape);
        CHECK(page.open());
        CHECK(page.done.empty());
        page.press("Rename###take.rename.first");
        ImGui::GetIO().AddInputCharactersUTF8("opening");
        page.frame();
        page.key(ImGuiKey_Enter);
        CHECK(page.done == std::vector<std::string>{"rename first opening"});
        CHECK(page.showing());
    }
    SECTION("Delete asks first") {
        page.press("Delete###take.delete.first");
        CHECK(page.done.empty());
        page.press("Move to Trash###take.trash.yes");
        CHECK(page.done == std::vector<std::string>{"delete first"});
        CHECK(page.showing());
    }
    SECTION("a show left with the question up leaves nothing behind") {
        page.press("Delete###take.delete.first");
        page.perform->leave();
        page.frame();
        CHECK_FALSE(page.open());
        CHECK(page.done.empty());
    }
}

TEST_CASE("the controls a project lists are on Perform, ridden with a mouse and asked about when the show ends", "[ui][perform][adr3421]") {
    using nlohmann::json;
    Page page;
    app::Engine& engine = page.engine;
    const auto value = [&](const char* path) { return engine.params().find(path)->baseComponent(0); };
    page.frame();
    CHECK_FALSE(page.findControl({"Project controls", "post/bloom/intensity"}, "##v").has_value()); // a project that lists none shows none

    REQUIRE(engine.applyProjectBlocks({{"sources", json::parse(R"([{"kind": "macro", "name": "knobs",
        "settings": {"knobs": [{"name": "next", "default": 0}, {"name": "hold", "default": 0}, {"name": "set", "default": 0}]}}])")}}).has_value());
    REQUIRE(engine.applyProjectBlocks({{"performControls", json::parse(R"([
        {"parameter": "macros/next", "label": "Next look", "as": "button"},
        {"parameter": "macros/hold", "label": "Hold looks", "as": "switch"},
        {"parameter": "macros/set", "label": "Colors", "as": "choices", "choices": [{"name": "Dusk", "value": 0}, {"name": "Neon", "value": 0.5}]},
        {"parameter": "post/bloom/intensity", "label": "Glow"}])")}}).has_value());
    page.port.quiet = true;
    st::ShowRides rides;
    rides.begin(page.port);
    const auto saved = engine.revisions().project;
    const float glow = value("post/bloom/intensity");

    // The button is on for as long as it is held.
    const std::optional<ImVec2> next = page.findControl({"Project controls", "macros/next"}, "Next look");
    REQUIRE(next.has_value());
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(next->x, next->y);
    page.frame();
    io.AddMouseButtonEvent(0, true);
    page.frame();
    page.frame();
    CHECK(value("macros/next") == 1.0f);
    io.AddMouseButtonEvent(0, false);
    page.frame();
    page.frame();
    CHECK(value("macros/next") == 0.0f);

    const std::optional<ImVec2> hold = page.findControl({"Project controls", "macros/hold"}, "##v");
    REQUIRE(hold.has_value());
    page.click(*hold);
    CHECK(value("macros/hold") == 1.0f);

    const std::optional<ImVec2> slider = page.findControl({"Project controls", "post/bloom/intensity"}, "##v");
    REQUIRE(slider.has_value());
    page.click(ImVec2(slider->x + 90.0f, slider->y)); // findControl stops at its left end
    CHECK(value("post/bloom/intensity") != glow);

    const std::optional<ImVec2> set = page.findControl({"Project controls", "macros/set"}, "##v");
    REQUIRE(set.has_value());
    page.click(*set);
    REQUIRE_FALSE(page.ctx->OpenPopupStack.empty());
    const ImGuiWindow* list = page.ctx->OpenPopupStack.back().Window;
    REQUIRE(list != nullptr);
    page.click(ImVec2(set->x, list->Pos.y + list->WindowPadding.y + ImGui::GetTextLineHeightWithSpacing() * 1.5f)); // the second of the list
    CHECK(value("macros/set") == 0.5f);

    CHECK(engine.revisions().project == saved); // the project is as saved as it was
    const auto moved = rides.changes(page.port);
    REQUIRE(moved.size() == 3);
    CHECK(moved[0].text == "Hold looks: off to on");
    CHECK(moved[1].text == "Colors: Dusk to Neon");
    CHECK(moved[2].label == "Glow");
    rides.putBack(page.port);
    CHECK(value("macros/hold") == 0.0f);
    CHECK(value("macros/set") == 0.0f);
    CHECK(value("post/bloom/intensity") == glow);
}

// ---- what a song project's show reacts to (ADR-3444) ------------------------------------------------------------------

TEST_CASE("Go live asks a song project what to react to, and a click on the answer is what the show gets",
          "[ui][perform][adr3444][real-input]") {
    Page page;
    std::optional<bool> answered;
    page.perform->host.songAnswer = [] { return std::optional<bool>(false); };
    page.perform->host.answerSong = [&](bool liveInput) { answered = liveInput; };
    page.store.session.project.state = "open";
    page.store.session.project.file = "/projects/a song/a song.json";
    page.store.session.project.writable = true;
    page.frame();
    page.sheets = true;
    page.perform->requestGoLive();
    page.frame();
    page.frame();

    auto& items = ui::e2e::ItemRegistry::get();
    items.enable(true);
    page.frame();
    page.frame();
    ui::e2e::Query q;
    q.label = "My live input";
    const ui::e2e::Item* answer = items.find(q);
    const std::optional<ImVec2> input = answer != nullptr ? std::optional(answer->centre()) : std::nullopt;
    items.enable(false);
    REQUIRE(input.has_value());
    page.click(*input);
    CHECK_FALSE(answered.has_value()); // nothing until the show starts
    CHECK(page.perform->gate().reactsToInput() == std::optional<bool>(true));
    CHECK(page.perform->gate().canConfirm());
}

TEST_CASE("Cmd+Shift+L held leaves Perform, and a tap of it does not", "[ui][perform][real-input]") {
    Page page;
    REQUIRE(page.controller.enter());
    page.store.workspace.current = ui::shell::WorkspaceId::Perform;
    page.frame();
    page.frame();
    REQUIRE(page.perform->live());
    const auto keys = [](bool down) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddKeyEvent(ImGuiMod_Super, down);
        io.AddKeyEvent(ImGuiMod_Shift, down);
        io.AddKeyEvent(ImGuiKey_L, down);
    };
    keys(true);
    for (int i = 0; i < 12; ++i) { // a fifth of a second
        page.frame();
    }
    keys(false);
    for (int i = 0; i < 120; ++i) {
        page.frame();
    }
    CHECK(page.perform->live());
    keys(true);
    for (int i = 0; i < 120 && page.perform->live(); ++i) {
        page.frame();
    }
    keys(false);
    CHECK_FALSE(page.perform->live());
}

TEST_CASE("The set list is cued with a click on a row's own button, and by Previous and Next", "[ui][perform][real-input]") {
    Page page;
    std::vector<int> cued;
    std::vector<int> steps;
    page.perform->host.setList = [] {
        st::SetListView v;
        v.rows = {{.index = 0, .name = "First", .current = true, .canCue = false}, {.index = 1, .name = "Second"},
                  {.index = 2, .name = "Third", .status = "file not found", .tone = st::Tone::Warn, .canCue = false}};
        v.canNext = true;
        return v;
    };
    page.perform->host.cue = [&](int index) { cued.push_back(index); };
    page.perform->host.step = [&](int by) { steps.push_back(by); };
    page.frame();
    page.frame();
    const std::optional<ImVec2> second = page.findControl({"Set list", "#1"}, "Cue");
    REQUIRE(second.has_value());
    page.click(*second);
    CHECK(cued == std::vector<int>{1});
    const std::optional<ImVec2> next = page.findControl({"Set list"}, "Next");
    REQUIRE(next.has_value());
    page.click(*next);
    CHECK(steps == std::vector<int>{1});
    CHECK(cued.size() == 1);
}

TEST_CASE("The values of one project of the set list are never put into the next", "[ui][perform][rides]") {
    Page page;
    const auto glow = [&] { return page.engine.params().find("post/bloom/intensity")->baseComponent(0); };
    const auto setGlow = [&](float v) { page.engine.params().find("post/bloom/intensity")->setBaseComponent(0, v); };
    const auto show = [&](const char* file) {
        page.store.session.project.file = file;
        page.store.session.project.state = "open";
        ++page.store.session.generation;
    };
    REQUIRE(page.engine.applyProjectBlocks({{"performControls", nlohmann::json::parse(
        R"([{"parameter": "post/bloom/intensity", "label": "Glow"}])")}}).has_value());
    setGlow(0.25f);
    show("/projects/a.json");
    REQUIRE(page.controller.enter());
    page.store.workspace.current = ui::shell::WorkspaceId::Perform;
    page.frame();
    REQUIRE(page.perform->live());

    SECTION("nothing moved in the next one: nothing is asked") {
        setGlow(0.75f); // the next project's own value
        show("/projects/b.json");
        page.frame();
        page.perform->leave();
        page.frame();
        CHECK_FALSE(page.perform->live());
        CHECK_FALSE(page.perform->questionOpen());
        page.perform->putRidesBack();
        CHECK(glow() == 0.75f);
    }
    SECTION("moved in the next one: it goes back to the next one's own value") {
        setGlow(0.5f); // moved in the first
        page.frame();
        setGlow(0.75f);
        show("/projects/b.json");
        page.frame();
        setGlow(1.0f);
        page.perform->leave();
        page.frame();
        REQUIRE(page.perform->questionOpen());
        page.perform->putRidesBack();
        CHECK(glow() == 0.75f);
    }
    SECTION("the next one arrives while the question is up: the question goes") {
        page.sheets = true;
        setGlow(0.5f);
        page.perform->leave();
        page.frame();
        page.frame();
        REQUIRE(page.perform->questionOpen());
        REQUIRE_FALSE(page.ctx->OpenPopupStack.empty());
        setGlow(0.75f);
        show("/projects/b.json");
        page.frame();
        page.frame();
        CHECK_FALSE(page.perform->questionOpen());
        CHECK(page.ctx->OpenPopupStack.empty());
        page.perform->putRidesBack();
        CHECK(glow() == 0.75f);
    }
}

TEST_CASE("Perform's record level falls gradually, by the shared meter", "[ui][perform][meters][adr3445]") {
    Page page;
    float level = 1.0f;
    page.perform->host.toggleRecord = [] {};
    page.perform->host.recordFacts = [&] {
        ui::workspace::RecordFacts f;
        f.recording = true;
        f.level = level;
        return f;
    };
    for (int i = 0; i < 30; ++i) {
        page.frame();
    }
    CHECK(page.perform->recordMeter().value > 0.99);
    level = 0.0f;
    page.frame();
    CHECK(page.perform->recordMeter().value > 0.9);
    for (int i = 0; i < 400; ++i) {
        page.frame();
    }
    CHECK(page.perform->recordMeter().value == 0.0);
}
