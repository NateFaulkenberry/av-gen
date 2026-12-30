// Results named in Create's chat are links: real mouse and keys through ImGui, headless (no window, no GPU). A click
// selects the result and brings its card into view, a result that is gone is struck through and does nothing, and Copy
// gives the text as it is shown.

#include "app/workspace_journal.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/create_workspace.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <unistd.h>

using namespace avgen;
using namespace avgen::ui;
using namespace avgen::ui::workspace;

namespace {

namespace fs = std::filesystem;

struct Studio {
    ImGuiContext* ctx = ImGui::CreateContext();
    studio::StudioStore store;
    CreateWorkspace ws{"s-links-now"};
    fs::path folder = fs::temp_directory_path() / fmt::format("avgen-result-links-{}", ::getpid());
    std::string clipboard;
    bool first = true;

    Studio() {
        fs::remove_all(folder);
        fs::create_directories(app::journalPath(folder).parent_path());
        const auto start = std::chrono::system_clock::now() - std::chrono::hours(24);
        const std::string at = app::journalTime(start + std::chrono::minutes(60));
        std::ofstream journal(app::journalPath(folder));
        app::JournalIteration it;
        it.id = "s-links/task-1";
        it.n = 1;
        it.request = "Show me some looks";
        it.at = at;
        journal << app::iterationRecord(it).dump() << '\n';
        app::JournalMessage reply;
        reply.id = orchestratorMessageId(it.id);
        reply.iteration = it.id;
        reply.role = "orchestrator";
        reply.text = "Done. The first is renders/step2/oldest.png and the sweep is renders/step2/swept.png here.";
        reply.at = app::journalTime(start + std::chrono::minutes(70));
        journal << app::messageRecord(reply).dump() << '\n';
        app::JournalOutcome o;
        o.iteration = it.id;
        o.state = "completed";
        o.summary = "Done";
        o.at = reply.at;
        journal << app::outcomeRecord(o).dump() << '\n';
        journal.close();

        // 24 renders: "oldest.png" is at the bottom of the list, "swept.png" is listed and no longer on disk.
        nlohmann::json rows = nlohmann::json::array();
        for (int i = 0; i < 24; ++i) {
            const std::string name = i == 0 ? "oldest" : i == 1 ? "swept" : fmt::format("take-{}", i);
            const fs::path file = folder / "renders" / "step2" / (name + ".png");
            fs::create_directories(file.parent_path());
            if (name != "swept") {
                std::ofstream(file) << "x";
            }
            const nlohmann::json row = {
                {"job", "job-" + name},
                {"kind", "still"},
                {"created", app::journalTime(start + std::chrono::minutes(61) + std::chrono::seconds(i))},
                {"files", {{{"path", file.string()}, {"frame", 0}, {"present", name != "swept"}}}}};
            rows.insert(rows.begin(), row);
        }

        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1400.0f, 800.0f);
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.ConfigMacOSXBehaviors = false;
        ImGuiPlatformIO& platform = ImGui::GetPlatformIO();
        platform.Platform_ClipboardUserData = &clipboard;
        platform.Platform_SetClipboardTextFn = [](ImGuiContext*, const char* words) {
            *static_cast<std::string*>(ImGui::GetPlatformIO().Platform_ClipboardUserData) = words;
        };
        REQUIRE(kit::loadFonts());
        ws.store = &store;
        session::SessionInfoView v;
        v.project.state = "open";
        v.project.file = (folder / "project.json").string();
        v.project.folder = folder.string();
        v.project.writable = true;
        v.revisions = {1, 1, 1, false};
        v.apiLevel = 3;
        store.applyInfo(v);
        ws.update();
        ws.showOutputs({{"outputs", rows}});
        frames(30);
    }
    ~Studio() {
        ImGui::DestroyContext(ctx);
        fs::remove_all(folder);
    }
    Studio(const Studio&) = delete;
    Studio& operator=(const Studio&) = delete;

    void frames(int n) {
        for (int i = 0; i < n; ++i) {
            ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
            ImGui::NewFrame();
            ws.update();
            const ImGuiID dock = ImGui::DockSpaceOverViewport(0, nullptr, ImGuiDockNodeFlags_None);
            ws.draw(dock, first);
            first = false;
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
    }
    void click(float x, float y) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(x, y);
        frames(2);
        io.AddMouseButtonEvent(0, true);
        frames(1);
        io.AddMouseButtonEvent(0, false);
        frames(3);
    }
    // How far the results list is scrolled.
    [[nodiscard]] float resultsScroll() const {
        float y = 0.0f;
        for (const ImGuiWindow* w : ctx->Windows) {
            if (std::string_view(w->Name).find("/cards_") != std::string_view::npos) {
                y = std::max(y, w->Scroll.y);
            }
        }
        return y;
    }
    [[nodiscard]] const kit::FlowDrawnWord* link(bool gone) const {
        for (const kit::FlowDrawnWord& w : ws.drawnLinks()) {
            if (w.gone == gone) {
                return &w;
            }
        }
        return nullptr;
    }
};

} // namespace

TEST_CASE("Create: a result named in the chat is a link that selects it and scrolls the list to it",
          "[ui][result-links]") {
    Studio s;
    const kit::FlowDrawnWord* found = s.link(false);
    REQUIRE(found != nullptr);
    const kit::FlowDrawnWord word = *found;
    CHECK(word.link == "job-oldest");
    REQUIRE(s.ws.viewer().state().a != "job-oldest");
    REQUIRE(s.resultsScroll() == 0.0f);
    s.click((word.x0 + word.x1) * 0.5f, (word.y0 + word.y1) * 0.5f);
    CHECK(s.ws.viewer().state().a == "job-oldest");
    CHECK(s.resultsScroll() > 0.0f);
}

TEST_CASE("Create: a result that is gone is struck through its middle and a click does nothing", "[ui][result-links]") {
    Studio s;
    const kit::FlowDrawnWord* found = s.link(true);
    REQUIRE(found != nullptr);
    const kit::FlowDrawnWord word = *found;
    CHECK(word.link.empty());
    CHECK(word.strikeY > word.y0 + (word.y1 - word.y0) * 0.35f);
    CHECK(word.strikeY < word.y0 + (word.y1 - word.y0) * 0.8f);
    const std::string before = s.ws.viewer().state().a;
    s.click((word.x0 + word.x1) * 0.5f, (word.y0 + word.y1) * 0.5f);
    CHECK(s.ws.viewer().state().a == before);
    CHECK(s.resultsScroll() == 0.0f);
}

TEST_CASE("Create: copying a message with results in it gives the text as shown", "[ui][result-links]") {
    Studio s;
    const kit::FlowDrawnWord* found = s.link(false);
    REQUIRE(found != nullptr);
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(found->x0 + 2.0f, (found->y0 + found->y1) * 0.5f);
    s.frames(2);
    for (const ImGuiKey key : {ImGuiKey_A, ImGuiKey_C}) {
        io.AddKeyEvent(ImGuiMod_Ctrl, true);
        io.AddKeyEvent(key, true);
        s.frames(2);
        io.AddKeyEvent(key, false);
        io.AddKeyEvent(ImGuiMod_Ctrl, false);
        s.frames(2);
    }
    CHECK(s.clipboard == "Done. The first is oldest.png and the sweep is swept.png here.");
}
