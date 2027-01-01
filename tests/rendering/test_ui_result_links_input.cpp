// Results named in Create's chat are links: real mouse and keys through ImGui, headless (no window). A click selects
// the result and brings its card into view, a result that is gone is struck through and does nothing, a link that wraps
// is underlined and clickable on both lines, and Copy gives the text as it is shown.
//
// `[.result-links-look]` (hidden) draws the chat in both themes into PNGs, for looking at:
// AVGEN_LOOK_DIR=<folder> avgen_render_tests '[result-links-look]'.

#include "rendering/imgui_errors.hpp"
#include "app/workspace_journal.hpp"
#include "assets/image.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/studio/store.hpp"
#include "ui/theme.hpp"
#include "ui/workspace/create_workspace.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <imgui.h>
#include <imgui_impl_wgpu.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

using namespace avgen;
using namespace avgen::ui;
using namespace avgen::ui::workspace;

namespace {

namespace fs = std::filesystem;

// Long enough to need two lines of the chat.
const std::string kLong = "the warm horizon take with the slower drift and the softer far ridge under evening light "
                          "after the second chorus with the gentle fog and the brighter water.png";

struct Look {
    bool light = false;
};

struct Studio {
    ImGuiContext* ctx = ImGui::CreateContext();
    studio::StudioStore store;
    CreateWorkspace ws{"s-links-now"};
    fs::path folder = fs::temp_directory_path() / fmt::format("avgen-result-links-{}", ::getpid());
    std::string clipboard;
    bool first = true;
    std::unique_ptr<gpu::Context> gpuContext; // only when the frames are drawn to a picture
    wgpu::Texture picture;

    // `full`: the agent's handed-over work and the held card too. `cleanedUp`: the clean-up has been through, so one render
    // is only a small copy and one agent preview is gone altogether.
    explicit Studio(bool full = false, std::optional<Look> look = std::nullopt, bool cleanedUp = false) {
        fs::remove_all(folder);
        fs::create_directories(app::journalPath(folder).parent_path());
        const auto start = std::chrono::system_clock::now() - std::chrono::hours(24);
        const auto time = [&](int minute) { return app::journalTime(start + std::chrono::minutes(minute)); };
        std::ofstream journal(app::journalPath(folder));
        app::JournalIteration it;
        it.id = "s-links/task-1";
        it.n = 1;
        it.request = "Show me some looks";
        it.at = time(60);
        journal << app::iterationRecord(it).dump() << '\n';
        const auto message = [&](const std::string& id, const std::string& role, const std::string& text,
                                 const std::string& agent = {}, const std::string& delegation = {}) {
            app::JournalMessage m;
            m.id = id;
            m.iteration = it.id;
            m.role = role;
            m.text = text;
            m.agent = agent;
            m.delegation = delegation;
            m.at = time(70);
            journal << app::messageRecord(m).dump() << '\n';
        };
        message(personMessageId(it.id, 1), "person", "Show me some looks");
        if (full) {
            app::JournalDelegation del;
            del.id = it.id + "/toolu_1";
            del.iteration = it.id;
            del.agent = "art";
            del.description = "Paint two studies of the glass tower";
            del.state = "completed";
            del.endedAt = 90.0;
            del.toolCalls = 8;
            del.tokens = 6000;
            del.at = time(65);
            for (const char* name : {"tower_study_a", "tower_study_b"}) {
                app::JournalProduced p;
                p.path = fmt::format("art/preview/{}.png", name);
                p.bytes = 1;
                p.sha256 = name;
                if (!cleanedUp || std::string_view(name) != "tower_study_a") {
                    touch(folder / p.path);
                }
                del.produced.push_back(p);
            }
            journal << app::delegationRecord(del).dump() << '\n';
            message(agentMessageId(it.id, "toolu_1"), "agent",
                    "Both studies are done. art/preview/tower_study_a.png is calmer; tower_study_b.png has more glow.",
                    "art", del.id);
            message(orchestratorMessageId(it.id), "orchestrator",
                    "Three looks are ready: renders/looks/dawn_glass.png, renders/looks/ember_tide.png and "
                    "night_reed.png. I removed renders/looks/paper_moth.png.\n\n"
                    "- For the second half I would keep the slow drift from the first pass, warm the horizon a little "
                    "and compare it with renders/looks/" + kLong + " before we decide.\n"
                    "- The longer one I dropped, after listening through the whole song twice with the lights turned down, "
                    "the cold blue pass with the hard edged water and the flat gray "
                    "sky that did not suit the song at all.png" + ", is not coming back.");
        } else {
            message(orchestratorMessageId(it.id), "orchestrator",
                    "Done. The first is renders/looks/oldest.png and the sweep is renders/looks/swept.png here.\n\n"
                    "- Compare it with renders/looks/" + kLong + " before we decide." +
                        (cleanedUp ? "\n\nThe tidied one was renders/looks/tidied.png." : ""));
        }
        app::JournalOutcome o;
        o.iteration = it.id;
        o.state = "completed";
        o.summary = "Done";
        o.at = time(71);
        journal << app::outcomeRecord(o).dump() << '\n';
        journal.close();

        // Renders, oldest first (so "oldest" is at the bottom of the list).
        std::vector<std::pair<std::string, bool>> renders;
        if (full) {
            renders = {{"dawn_glass.png", true},
                       {"ember_tide.png", true},
                       {"night_reed.png", true},
                       {"paper_moth.png", false},
                       {kLong, true},
                       {"the cold blue pass with the hard edged water and the flat gray sky that did not suit the song "
                        "at all.png",
                        false}};
        } else {
            renders = {{"oldest.png", true}, {"swept.png", false}, {kLong, true}};
            for (int i = 0; i < 22; ++i) {
                renders.emplace_back(fmt::format("take-{}.png", i), true);
            }
        }
        if (cleanedUp && !full) {
            renders.insert(renders.begin(), {"tidied.png", false}); // not the newest, which is selected already
        }
        nlohmann::json rows = nlohmann::json::array();
        for (std::size_t i = 0; i < renders.size(); ++i) {
            const auto& [name, present] = renders[i];
            const fs::path file = folder / "renders" / "looks" / name;
            if (present) {
                touch(file);
            }
            nlohmann::json row = {
                {"job", "job-" + fs::path(name).stem().string()},
                {"kind", "still"},
                {"created", app::journalTime(start + std::chrono::minutes(61) + std::chrono::seconds(i))},
                {"files", {{{"path", file.string()}, {"frame", 0}, {"present", present}}}}};
            if (cleanedUp && name == "tidied.png") {
                const fs::path small = folder / ".avgen" / "studio" / "kept" / "pic-tidied.jpg";
                touch(small);
                row["files"][0]["smallCopies"] = {small.string()};
            }
            rows.insert(rows.begin(), row);
        }

        testui::failOnImGuiErrors();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1400.0f, full ? 1000.0f : 800.0f);
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.ConfigMacOSXBehaviors = false;
        ImGuiPlatformIO& platform = ImGui::GetPlatformIO();
        platform.Platform_ClipboardUserData = &clipboard;
        platform.Platform_SetClipboardTextFn = [](ImGuiContext*, const char* words) {
            *static_cast<std::string*>(ImGui::GetPlatformIO().Platform_ClipboardUserData) = words;
        };
        if (look) {
            ui::applyTheme(look->light ? app::AppearanceTheme::Light : app::AppearanceTheme::Dark);
            io.DisplayFramebufferScale = ImVec2(2.0f, 2.0f);
        }
        REQUIRE(kit::loadFonts());
        if (look) {
            openPicture();
        }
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
        if (full) {
            ws.expandDelegations(true);
            auto task = std::make_shared<ai::AgentTask>("Tidy the looks");
            ai::Decision d;
            d.id = "s-links-now/d1";
            d.prompt = "Keep renders/looks/dawn_glass.png as the opening look, or go with ember_tide.png?";
            d.options = {{"yes", "Keep it", false}, {"no", "Use the other", false}};
            d.defaultOption = "yes";
            ai::TaskHold hold;
            hold.reason = ai::TaskHold::Reason::Decision;
            hold.decision = d;
            task->setState(ai::TaskState::Held);
            task->setHold(hold);
            // The log as the plane's tasks would fill it; the workspace has no plane here.
            static_cast<void>(const_cast<IterationLog&>(ws.model().log())
                                  .sync({task}, app::journalTime(std::chrono::system_clock::now())));
        }
        frames(30);
    }
    ~Studio() {
        if (gpuContext) {
            ImGui_ImplWGPU_Shutdown();
        }
        ImGui::DestroyContext(ctx);
        fs::remove_all(folder);
    }
    Studio(const Studio&) = delete;
    Studio& operator=(const Studio&) = delete;

    static void touch(const fs::path& p) {
        fs::create_directories(p.parent_path());
        std::ofstream(p) << "x";
    }

    [[nodiscard]] std::uint32_t pixelsWide() const {
        return static_cast<std::uint32_t>(ImGui::GetIO().DisplaySize.x * ImGui::GetIO().DisplayFramebufferScale.x);
    }
    [[nodiscard]] std::uint32_t pixelsHigh() const {
        return static_cast<std::uint32_t>(ImGui::GetIO().DisplaySize.y * ImGui::GetIO().DisplayFramebufferScale.y);
    }
    void openPicture() {
        auto made = gpu::Context::create(gpu::ContextDesc{});
        REQUIRE(made.has_value());
        gpuContext = std::move(*made);
        ImGui_ImplWGPU_InitInfo info;
        info.Device = gpuContext->device().Get();
        info.NumFramesInFlight = 1;
        info.RenderTargetFormat = WGPUTextureFormat_RGBA8Unorm;
        info.DepthStencilFormat = WGPUTextureFormat_Undefined;
        REQUIRE(ImGui_ImplWGPU_Init(&info));
        wgpu::TextureDescriptor t{};
        t.size = {pixelsWide(), pixelsHigh(), 1};
        t.format = wgpu::TextureFormat::RGBA8Unorm;
        t.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc;
        picture = gpuContext->device().CreateTexture(&t);
    }
    void drawPicture() {
        wgpu::CommandEncoder encoder = gpuContext->device().CreateCommandEncoder();
        wgpu::RenderPassColorAttachment color{};
        color.view = picture.CreateView();
        color.loadOp = wgpu::LoadOp::Clear;
        color.storeOp = wgpu::StoreOp::Store;
        color.clearValue = {0.0, 0.0, 0.0, 1.0};
        wgpu::RenderPassDescriptor pass{};
        pass.colorAttachmentCount = 1;
        pass.colorAttachments = &color;
        wgpu::RenderPassEncoder rp = encoder.BeginRenderPass(&pass);
        ImGui_ImplWGPU_RenderDrawData(ImGui::GetDrawData(), rp.Get());
        rp.End();
        const wgpu::CommandBuffer commands = encoder.Finish();
        gpuContext->queue().Submit(1, &commands);
    }
    void save(const fs::path& file) {
        auto image = gpu::readTexture8(*gpuContext, picture, pixelsWide(), pixelsHigh(), false);
        REQUIRE(image.has_value());
        REQUIRE(assets::writePng(file, image->width, image->height, image->rgba).has_value());
    }

    void frames(int n) {
        for (int i = 0; i < n; ++i) {
            ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
            if (gpuContext) {
                ImGui_ImplWGPU_NewFrame();
            }
            ImGui::NewFrame();
            ws.update();
            const ImGuiID dock = ImGui::DockSpaceOverViewport(0, nullptr, ImGuiDockNodeFlags_None);
            ws.draw(dock, first);
            first = false;
            ImGui::Render();
            if (gpuContext) {
                drawPicture();
                continue;
            }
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
    void click(float x, float y, int button = 0) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(x, y);
        frames(2);
        io.AddMouseButtonEvent(button, true);
        frames(1);
        io.AddMouseButtonEvent(button, false);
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
    [[nodiscard]] std::vector<kit::FlowDrawnWord> words(std::string_view job) const {
        std::vector<kit::FlowDrawnWord> out;
        for (const kit::FlowDrawnWord& w : ws.drawnLinks()) {
            if (w.link == job) {
                out.push_back(w);
            }
        }
        return out;
    }
    // What was really drawn: a thin filled rectangle starting at the word's left edge. Its height within the word's
    // line, 0 (top) to 1 (bottom); -1 when there is none.
    [[nodiscard]] static float lineUnder(const kit::FlowDrawnWord& w) {
        const ImDrawData* data = ImGui::GetDrawData();
        for (const ImDrawList* list : data->CmdLists) {
            for (int i = 0; i + 3 < list->VtxBuffer.Size; ++i) {
                const ImVec2 a = list->VtxBuffer[i].pos;
                const ImVec2 c = list->VtxBuffer[i + 2].pos;
                const float thick = c.y - a.y;
                if (std::abs(a.x - w.x0) < 0.5f && thick >= 0.5f && thick <= 3.0f && c.x - a.x > 8.0f &&
                    a.y > w.y0 && a.y < w.y1 + 3.0f) {
                    return (a.y - w.y0) / (w.y1 - w.y0);
                }
            }
        }
        return -1.0f;
    }
};

} // namespace

TEST_CASE("Create: a click on a result named in the chat selects it", "[ui][result-links]") {
    Studio s;
    const auto found = s.words("job-oldest");
    REQUIRE(found.size() == 1);
    REQUIRE(s.ws.viewer().state().a != "job-oldest");
    s.click((found[0].x0 + found[0].x1) * 0.5f, (found[0].y0 + found[0].y1) * 0.5f);
    CHECK(s.ws.viewer().state().a == "job-oldest");
}

TEST_CASE("Create: a click on a result named in the chat scrolls the list to its card", "[ui][result-links]") {
    Studio s;
    const auto found = s.words("job-oldest");
    REQUIRE(found.size() == 1);
    REQUIRE(s.resultsScroll() == 0.0f);
    s.click((found[0].x0 + found[0].x1) * 0.5f, (found[0].y0 + found[0].y1) * 0.5f);
    CHECK(s.resultsScroll() > 0.0f);
}

TEST_CASE("Create: a long name on the picture ends before the pencil", "[ui][result-links]") {
    Studio s(true);
    const std::string job = "job-" + fs::path(kLong).stem().string();
    const auto found = s.words(job);
    REQUIRE_FALSE(found.empty());
    s.click((found[0].x0 + found[0].x1) * 0.5f, (found[0].y0 + found[0].y1) * 0.5f);
    const ResultViewer& viewer = s.ws.viewer();
    REQUIRE(viewer.state().a == job);
    REQUIRE(viewer.panes().size() == 1);
    REQUIRE(viewer.pencilRect().w > 0.0f);
    const ViewRect name = viewer.panes().front().nameRect;
    CHECK(name.w > 100.0f);
    CHECK(name.x + name.w <= viewer.pencilRect().x);
}

TEST_CASE("Create: a result that is gone is struck through its middle and a click does nothing", "[ui][result-links]") {
    Studio s;
    std::optional<kit::FlowDrawnWord> gone;
    for (const kit::FlowDrawnWord& w : s.ws.drawnLinks()) {
        if (w.gone) {
            gone = w;
        }
    }
    REQUIRE(gone.has_value());
    CHECK(gone->link.empty());
    const float at = Studio::lineUnder(*gone);
    CHECK(at > 0.35f);
    CHECK(at < 0.75f);
    const std::string before = s.ws.viewer().state().a;
    s.click((gone->x0 + gone->x1) * 0.5f, (gone->y0 + gone->y1) * 0.5f);
    CHECK(s.ws.viewer().state().a == before);
    CHECK(s.resultsScroll() == 0.0f);
}

TEST_CASE("Create: a link that wraps is underlined and clickable on both lines", "[ui][result-links]") {
    const std::string job = "job-" + fs::path(kLong).stem().string();
    for (const bool secondLine : {false, true}) {
        Studio s;
        const auto found = s.words(job);
        REQUIRE(found.size() > 1);
        REQUIRE(found.front().y0 < found.back().y0);
        for (const kit::FlowDrawnWord& w : {found.front(), found.back()}) {
            CHECK(Studio::lineUnder(w) > 0.75f);
        }
        const kit::FlowDrawnWord w = secondLine ? found.back() : found.front();
        REQUIRE(s.ws.viewer().state().a != job);
        s.click((w.x0 + w.x1) * 0.5f, (w.y0 + w.y1) * 0.5f);
        CHECK(s.ws.viewer().state().a == job);
    }
}

TEST_CASE("Create: a crossed-out name that wraps is struck through on each line", "[ui][result-links]") {
    Studio s(true);
    std::vector<float> lines; // the heights at which crossed-out words were drawn
    for (const kit::FlowDrawnWord& w : s.ws.drawnLinks()) {
        if (!w.gone) {
            continue;
        }
        const float at = Studio::lineUnder(w);
        CHECK(at > 0.35f);
        CHECK(at < 0.75f);
        if (std::find(lines.begin(), lines.end(), w.y0) == lines.end()) {
            lines.push_back(w.y0);
        }
    }
    CHECK(lines.size() >= 3); // the short name, and the two lines of the long one
}

TEST_CASE("Create: Copy on a message with results in it gives the text as shown", "[ui][result-links]") {
    Studio s;
    const auto found = s.words("job-oldest");
    REQUIRE(found.size() == 1);
    // The right-click menu's Copy, with nothing selected: the whole message.
    const float x = found[0].x0 + 2.0f;
    const float y = (found[0].y0 + found[0].y1) * 0.5f;
    s.click(x, y, 1);
    const ImVec2 pad = ImGui::GetStyle().WindowPadding;
    s.click(x + pad.x + 6.0f, y + pad.y + ImGui::GetFontSize() * 0.5f);
    INFO(s.clipboard);
    CHECK(s.clipboard.find("The first is oldest.png and the sweep is swept.png here.") != std::string::npos);
    CHECK(s.clipboard.find("renders/") == std::string::npos);
}

TEST_CASE("Create: pictures of result links in the chat", "[.result-links-look]") {
    const char* out = std::getenv("AVGEN_LOOK_DIR");
    REQUIRE(out != nullptr);
    fs::create_directories(out);
    for (const bool light : {false, true}) {
        Studio s(true, Look{light});
        s.frames(10);
        s.save(fs::path(out) / fmt::format("chat-{}.png", light ? "light" : "dark"));
    }
}

TEST_CASE("Create: a click on a tidied result's name opens its small copy", "[ui][result-links][cleanup]") {
    Studio s(false, std::nullopt, true);
    const auto found = s.words("job-tidied");
    REQUIRE(found.size() == 1);
    CHECK_FALSE(found[0].gone);
    REQUIRE(s.ws.viewer().state().a != "job-tidied");
    s.click((found[0].x0 + found[0].x1) * 0.5f, (found[0].y0 + found[0].y1) * 0.5f);
    CHECK(s.ws.viewer().state().a == "job-tidied");
}

TEST_CASE("Create: a preview the clean-up removed altogether is crossed out", "[ui][result-links][cleanup]") {
    const auto crossed = [](const Studio& s) {
        return std::count_if(s.ws.drawnLinks().begin(), s.ws.drawnLinks().end(),
                             [](const kit::FlowDrawnWord& w) { return w.gone; });
    };
    std::ptrdiff_t was = 0;
    {
        Studio before(true);
        was = crossed(before);
    }
    const Studio after(true, std::nullopt, true);
    CHECK(crossed(after) > was); // its name in the agent's message
}
