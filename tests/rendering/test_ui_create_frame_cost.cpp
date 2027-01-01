// ADR-3374: what a frame of the Create window costs with a long conversation, headless (ImGui, no window, no GPU). The
// whole workspace runs as Studio runs it (`update`, then `draw` into a dockspace), over a synthetic project the size of a
// real one: N iterations, each with two delegations (their records carry JSON) and six results.
//
// `[.create-bench]` prints ms per frame at several lengths (hidden: it is a measurement, not a check). The check counts
// what was made again, not time: frames in which nothing changed make nothing again.

#include "rendering/imgui_errors.hpp"
#include "app/workspace_journal.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/create_workspace.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <unistd.h>
#include <vector>

using namespace avgen;
using namespace avgen::ui;
using namespace avgen::ui::workspace;

namespace {

namespace fs = std::filesystem;

struct LongProject {
    fs::path folder;
    nlohmann::json outputs;
};

void touch(const fs::path& p) {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << "x";
}

// `n` iterations; per iteration: a message, a reply, two delegations with JSON and two previews, and four renders.
LongProject longProject(int n) {
    LongProject out;
    out.folder = fs::temp_directory_path() / fmt::format("avgen-create-cost-{}-{}", n, ::getpid());
    fs::remove_all(out.folder);
    fs::create_directories(out.folder);
    fs::create_directories(app::journalPath(out.folder).parent_path());
    std::ofstream journal(app::journalPath(out.folder));
    REQUIRE(journal.good());
    const auto start = std::chrono::system_clock::now() - std::chrono::hours(24 * 3);
    nlohmann::json rows = nlohmann::json::array();
    const std::string words =
        "Make the lake darker and let the fog move with the bass; keep the far ridge readable and warm the horizon. ";
    for (int i = 1; i <= n; ++i) {
        const std::string at = app::journalTime(start + std::chrono::minutes(i * 10));
        const std::string end = app::journalTime(start + std::chrono::minutes(i * 10 + 8));
        const std::string id = fmt::format("s-bench/task-{}", i);
        app::JournalIteration it;
        it.id = id;
        it.n = i;
        it.request = words;
        it.at = at;
        journal << app::iterationRecord(it).dump() << '\n';
        app::JournalMessage m;
        m.id = personMessageId(id, 1);
        m.iteration = id;
        m.role = "person";
        m.text = words + words;
        m.at = at;
        journal << app::messageRecord(m).dump() << '\n';
        for (int d = 0; d < 2; ++d) {
            app::JournalDelegation del;
            del.id = fmt::format("{}/toolu_{}_{}", id, i, d);
            del.iteration = id;
            del.agent = d == 0 ? "art" : "engine";
            del.description = "Model the obelisk and hand it over with its textures";
            del.state = "completed";
            del.endedAt = 120.0;
            del.toolCalls = 24;
            del.tokens = 18000;
            del.at = end;
            app::JournalProduced p;
            p.path = fmt::format("art/preview/it{}-{}.png", i, d);
            p.bytes = 1;
            p.sha256 = fmt::format("sha-{}-{}", i, d);
            touch(out.folder / p.path);
            del.produced.push_back(p);
            journal << app::delegationRecord(del).dump() << '\n';
            app::JournalMessage a;
            a.id = agentMessageId(id, fmt::format("toolu_{}_{}", i, d));
            a.iteration = id;
            a.role = "agent";
            a.agent = del.agent;
            a.delegation = del.id;
            a.text = words + words + words;
            a.at = end;
            journal << app::messageRecord(a).dump() << '\n';
        }
        app::JournalOutcome o;
        o.iteration = id;
        o.state = "completed";
        o.summary = words;
        o.toolCalls = 48;
        o.changedTargets = {"fog.density", "water.colour", "sky.horizon"};
        o.affected = {{"nodes", {"lake", "ridge", "fog"}}, {"routes", {"bass>fog"}}, {"files", {"assets/obelisk.glb"}}};
        o.byAgent = {{"art", {{"toolCalls", 24}, {"tokens", {{"in", 9000}, {"out", 900}}}}},
                     {"engine", {{"toolCalls", 24}, {"tokens", {{"in", 9000}, {"out", 900}}}}}};
        o.at = end;
        journal << app::outcomeRecord(o).dump() << '\n';
        app::JournalMessage reply;
        reply.id = orchestratorMessageId(id);
        reply.iteration = id;
        reply.role = "orchestrator";
        reply.text = "## What changed\n- " + words + "\n- " + words + "\n\nRender **two** stills to compare.";
        reply.at = end;
        journal << app::messageRecord(reply).dump() << '\n';
        for (int k = 0; k < 4; ++k) {
            const fs::path file = out.folder / "renders" / fmt::format("it{}-{}.png", i, k);
            touch(file);
            rows.push_back({{"job", fmt::format("job-{}-{}", i, k)},
                            {"kind", "still"},
                            {"created", app::journalTime(start + std::chrono::minutes(i * 10 + 1 + k))},
                            {"files", {{{"path", file.string()}, {"frame", 0}, {"present", true}}}}});
        }
    }
    out.outputs = {{"outputs", rows}};
    return out;
}

session::SessionInfoView openAt(const fs::path& folder) {
    session::SessionInfoView v;
    v.project.state = "open";
    v.project.file = (folder / "project.json").string();
    v.project.folder = folder.string();
    v.project.writable = true;
    v.revisions = {1, 1, 1, false};
    v.apiLevel = 3;
    return v;
}

struct Window {
    ImGuiContext* ctx = ImGui::CreateContext();
    bool fonts = false;
    studio::StudioStore store;
    CreateWorkspace ws{"s-bench-now"};
    bool first = true;

    explicit Window(const LongProject& p) {
        testui::failOnImGuiErrors();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1600.0f, 1000.0f);
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        fonts = kit::loadFonts();
        ws.store = &store;
        store.applyInfo(openAt(p.folder));
        ws.update();
        ws.showOutputs(p.outputs);
    }
    ~Window() { ImGui::DestroyContext(ctx); }
    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;

    // One frame as Studio makes it; returns the milliseconds spent in the workspace's own work.
    double frame() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        const auto t0 = std::chrono::steady_clock::now();
        ws.update();
        const ImGuiID dock = ImGui::DockSpaceOverViewport(0, nullptr, ImGuiDockNodeFlags_None);
        ws.draw(dock, first);
        const auto t1 = std::chrono::steady_clock::now();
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
        return std::chrono::duration<double, std::milli>(t1 - t0).count();
    }
};

} // namespace

TEST_CASE("Create frame cost against the length of the conversation", "[.create-bench]") {
    for (const int n : {10, 50, 100, 200}) {
        const LongProject p = longProject(n);
        Window w(p);
        REQUIRE(w.fonts);
        for (int i = 0; i < 20; ++i) {
            (void)w.frame();
        }
        REQUIRE(w.ws.model().log().iterations().size() == static_cast<std::size_t>(n));
        REQUIRE(w.ws.threadRows().size() > static_cast<std::size_t>(n * 3));
        std::vector<double> ms;
        for (int i = 0; i < 200; ++i) {
            ms.push_back(w.frame());
        }
        std::sort(ms.begin(), ms.end());
        double sum = 0.0;
        for (const double m : ms) {
            sum += m;
        }
        std::printf("create-bench: %3d iterations, %4d results: mean %.3f ms, median %.3f ms, p95 %.3f ms, max %.3f ms\n",
                    n, n * 6, sum / static_cast<double>(ms.size()), ms[ms.size() / 2], ms[ms.size() * 95 / 100], ms.back());
        std::fflush(stdout);
        fs::remove_all(p.folder);
    }
}

TEST_CASE("Create: a frame in which nothing changed makes nothing again, and what changes still shows",
          "[ui][create-cost]") {
    const LongProject p = longProject(12);
    Window w(p);
    REQUIRE(w.fonts);
    for (int i = 0; i < 30; ++i) {
        (void)w.frame();
    }
    const CreateWorkspace::FrameWork before = w.ws.frameWork();
    REQUIRE(before.threads > 0);
    REQUIRE(before.results > 0);
    for (int i = 0; i < 200; ++i) {
        (void)w.frame();
    }
    const CreateWorkspace::FrameWork still = w.ws.frameWork();
    CHECK(w.ws.threadScrollY() >= w.ws.threadScrollMax() - 1.0f); // following: at the very end
    CHECK(still.threads == before.threads);
    CHECK(still.headers == before.headers);
    CHECK(still.results <= before.results + 1); // the clock may pass a minute meanwhile
    CHECK(still.agents == before.agents);
    CHECK(still.looks == before.looks);

    // A preview deleted on disk is seen by the watch, and its card says so.
    const auto preview = [&] {
        for (const ResultGroup& g : w.ws.results()) {
            for (const ResultCard& c : g.cards) {
                if (c.image.find("art/preview/it3-0.png") != std::string::npos) {
                    return std::optional<bool>(c.present);
                }
            }
        }
        return std::optional<bool>();
    };
    REQUIRE(preview() == std::optional<bool>(true));
    fs::remove(p.folder / "art/preview/it3-0.png");
    w.ws.lookAtDiskNow();
    (void)w.frame();
    CHECK(preview() != std::optional<bool>(true)); // gone, or shown as no longer on disk

    // A new render is a new card at once.
    const auto cards = [&] {
        std::size_t n = 0;
        for (const ResultGroup& g : w.ws.results()) {
            n += g.cards.size();
        }
        return n;
    };
    const std::size_t had = cards();
    nlohmann::json more = p.outputs;
    const fs::path file = p.folder / "renders" / "new.png";
    touch(file);
    more["outputs"].push_back({{"job", "job-new"},
                               {"kind", "still"},
                               {"created", app::journalTime(std::chrono::system_clock::now())},
                               {"files", {{{"path", file.string()}, {"frame", 0}, {"present", true}}}}});
    w.ws.showOutputs(more);
    (void)w.frame();
    CHECK(cards() == had + 1);
    fs::remove_all(p.folder);
}
