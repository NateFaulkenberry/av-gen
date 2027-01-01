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
    explicit Studio(ImVec2 size, WorkspaceId on) : page(size) {
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        rig.store.workspace.current = on;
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
    void project(const char* name) {
        st::NewProjectRequest r;
        r.name = name;
        r.location = rig.projects;
        REQUIRE(rig.controller->newProject(r));
        REQUIRE(rig.until([&] { return rig.store.session.projectOpen() && !rig.controller->busy() && rig.controller->projectState().is_object(); }));
        page.frames(4);
    }
    // A project whose files hold `more` on top of what a new one has: it is made, closed, changed on disk and opened.
    void project(const char* name, const json& more, const json& scene = nullptr) {
        project(name);
        const fs::path file = rig.store.session.project.file;
        REQUIRE(rig.controller->close());
        REQUIRE(rig.until([&] { return !rig.store.session.projectOpen() && !rig.controller->busy(); }));
        json doc = json::parse(std::ifstream(file));
        if (!scene.is_null()) {
            std::ofstream(file.parent_path() / "made.scene.json") << scene.dump();
            doc["assets"]["scene"] = {{"kind", "composition"}, {"path", "made.scene.json"}};
        }
        doc.merge_patch(more);
        std::ofstream(file) << doc.dump();
        REQUIRE(rig.controller->open(file));
        REQUIRE(rig.until([&] { return rig.store.session.projectOpen() && !rig.controller->busy() && rig.controller->projectState().is_object(); }));
        page.frames(4);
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
