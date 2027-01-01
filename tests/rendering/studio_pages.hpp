#pragma once

// Home and Overview over a real controller, session and engine, for the tests that press them and the ones that look.

#include "rendering/project_rig.hpp"
#include "rendering/ui_page.hpp"
#include "ui/studio/project_surfaces.hpp"

#include <fstream>

namespace testui {

namespace st = avgen::ui::studio;
using avgen::ui::shell::WorkspaceId;

// The surfaces over a real project, in a window of `size`.
struct Studio {
    Rig rig;
    st::SurfaceState ui;
    st::SurfaceHost host;
    Page page;
    WorkspaceId on; // the page looked at: with no shell, nothing else lands an opened project on it
    explicit Studio(ImVec2 size, WorkspaceId shown) : page(size), on(shown) {
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        rig.store.workspace.current = on;
        rig.store.availability = us::AvailabilityCache(rig.op->session()); // as Studio does
        page.body = [this] {
            rig.service();
            const ImGuiID dock = ImGui::DockSpaceOverViewport(0, nullptr, ImGuiDockNodeFlags_None);
            if (rig.store.workspace.current == WorkspaceId::Overview) {
                (void)st::drawProjectWorkspace(*rig.controller, rig.store, ui, host, WorkspaceId::Overview, dock);
            }
            st::drawProjectSurfaces(*rig.controller, rig.store, ui, host);
        };
    }
    fs::path recent(const char* name, std::int64_t when, bool there = true) {
        const fs::path file = rig.projects / name / (std::string(name) + ".json");
        if (there) {
            fs::create_directories(file.parent_path());
            std::ofstream(file) << "{}";
        }
        rig.recent.opened(file, when);
        return file;
    }
    // The same as a package, which is how AV Gen makes one.
    fs::path recentPackage(const char* name, std::int64_t when, bool there = true) {
        const fs::path file = rig.projects / (std::string(name) + ".avgen") / (std::string(name) + ".json");
        if (there) {
            fs::create_directories(file.parent_path());
            std::ofstream(file) << "{}";
        }
        rig.recent.opened(file, when);
        return file;
    }
    void close() {
        REQUIRE(rig.controller->close());
        REQUIRE(rig.until([&] { return !rig.store.session.projectOpen() && !rig.controller->busy(); }));
    }
    void opened() {
        const bool there = rig.until([&] { return rig.store.session.projectOpen() && !rig.controller->busy() && rig.controller->projectState().is_object(); });
        INFO((rig.controller->failure() ? rig.controller->failure()->title + ": " + rig.controller->failure()->error.message : std::string("no failure")));
        INFO("asks " << (rig.controller->pendingAsk() ? rig.controller->pendingAsk()->title : std::string("nothing")));
        REQUIRE(there);
        (void)rig.store.setWorkspace(on); // refused on Home, which has no project open
        page.frames(4);
    }
    // A project that opens, made and closed again.
    fs::path recentProject(const char* name, std::int64_t when) {
        project(name);
        const fs::path file = rig.store.session.project.file;
        close();
        rig.recent.opened(file, when);
        return file;
    }
    void project(const char* name) {
        st::NewProjectRequest r;
        r.name = name;
        r.location = rig.projects;
        REQUIRE(rig.controller->newProject(r));
        opened();
    }
    // A project whose files hold `more` on top of what a new one has: it is made, closed, changed on disk and opened.
    // `put` lays more files in its folder.
    void project(const char* name, const json& more, const json& scene = nullptr, const std::function<void(const fs::path&)>& put = {}) {
        project(name);
        const fs::path file = rig.store.session.project.file;
        close();
        if (put) {
            put(file.parent_path());
        }
        json doc = json::parse(std::ifstream(file));
        if (!scene.is_null()) {
            std::ofstream(file.parent_path() / "made.scene.json") << scene.dump();
            doc["assets"]["scene"] = {{"kind", "composition"}, {"path", "made.scene.json"}};
        }
        doc.merge_patch(more);
        std::ofstream(file) << doc.dump();
        REQUIRE(rig.controller->open(file));
        opened();
    }
    template <typename Done>
    bool until(Done done) {
        for (int i = 0; i < 2000 && !done(); ++i) {
            page.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return done();
    }
};

} // namespace testui
