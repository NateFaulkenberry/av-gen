#pragma once

// A real ProjectController over a real operator session and engine, in a folder of its own, for the tests that press the
// project's dialogs and pages.

#include "api/session.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/recent_files.hpp"
#include "audio/audio_file.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/session_client.hpp"
#include "ui/session/views.hpp"
#include "ui/studio/project_controller.hpp"
#include "ui/studio/store.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <numbers>
#include <thread>
#include <unistd.h>

namespace testui {

using namespace avgen;
using namespace avgen::ui::studio;
using nlohmann::json;
namespace us = avgen::ui::session;
namespace fs = std::filesystem;

inline void writeWav(const fs::path& file, double hz) {
    fs::create_directories(file.parent_path());
    std::vector<float> samples(8000);
    for (std::size_t i = 0; i < samples.size(); ++i) {
        samples[i] = static_cast<float>(0.3 * std::sin(2.0 * std::numbers::pi * hz * static_cast<double>(i) / 8000.0));
    }
    REQUIRE(audio::AudioFile::fromInterleaved(std::move(samples), 1, 8000).writeWav(file).has_value());
}

struct Rig {
    fs::path root = fs::temp_directory_path() / ("avgen-selfc-input-" + std::to_string(::getpid()));
    fs::path projects = root / "Shows";
    fs::path songs = root / "songs"; // outside every project
    app::Engine engine{app::EngineMode::Offline};
    app::EditSystem edits;
    std::unique_ptr<api::LocalHost> host;
    std::unique_ptr<us::OperatorSession> op;
    std::unique_ptr<us::SessionClient> client;
    StudioStore store;
    app::RecentFiles recent{root / "prefs" / "recent.json"};
    std::unique_ptr<ProjectController> controller;
    bool inShow = false; // as the engine says of itself

    explicit Rig(std::vector<fs::path> bundled = {}) {
        fs::remove_all(root);
        edits.attach(&engine);
        host = std::make_unique<api::LocalHost>(engine);
        fs::create_directories(projects);
        fs::create_directories(songs);
        us::OperatorRoots roots;
        roots.readRoots = {root};
        auto made = us::OperatorSession::create(*host, engine, edits, us::operatorSessionOptions(roots));
        REQUIRE(made.has_value());
        op = std::move(*made);
        op->session().pump();
        client = std::make_unique<us::SessionClient>(op->session());
        ProjectHooks hooks;
        hooks.now = [] { // as Studio's: without a clock no card on Home says when its project was last opened
            return static_cast<std::int64_t>(
                std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
        };
        hooks.allowFolder = [this](const fs::path& folder) {
            const auto r = op->session().grantWriteRoot(folder);
            return r ? std::string() : r.error().message;
        };
        hooks.showActiveNow = [this] { return inShow || store.show.active; };
        hooks.leftOut = [this] { // as Application's
            std::vector<LeftOut> out;
            for (app::Engine::LeftOut& l : engine.leftOut(inShow)) {
                out.push_back({l.kind, l.name, l.file, l.detail});
            }
            return out;
        };
        hooks.allowLeftOut = [this](const std::string& kind) {
            const auto done = engine.allowLeftOut(kind, root / "allow.json");
            return done ? std::string() : done.error().message;
        };
        hooks.currentOpenRecord = [this] {
            OpenRecord rec;
            rec.warnings = engine.projectWarnings();
            return rec;
        };
        controller = std::make_unique<ProjectController>(*client, store, recent, std::move(bundled),
                                                         ProjectSettings{root, false}, std::move(hooks));
        service();
    }
    ~Rig() {
        controller.reset();
        client.reset();
        op.reset();
        fs::remove_all(root);
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    void service() {
        op->session().pump();
        client->beginFrame();
        const api::CallResult info = op->session().call("session.info", json::object());
        REQUIRE(info.success);
        (void)store.applyInfo(us::parseSessionInfo(info.result));
        controller->service();
    }
    template <typename Pred>
    bool until(Pred done, int maxMs = 20'000) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{maxMs};
        while (!done() && std::chrono::steady_clock::now() < deadline) {
            service();
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        service();
        return done();
    }
};

} // namespace testui
