// Studio E2E: the Render workspace (spec category N, with its form inputs from H). A short, small PNG render typed into
// the form by hand and started with the Render button: the frames must land in the project's folder and the job must
// show in Finished files. A range that ends before it starts must not start anything. Never a long or large render.

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"

#include <fmt/format.h>

#include <filesystem>

namespace avgen::app::e2e {

namespace fs = std::filesystem;

namespace {

constexpr const char* kRender = "###render.body";

int pngsIn(const fs::path& dir) {
    std::error_code ec;
    int n = 0;
    if (!fs::is_directory(dir, ec)) {
        return 0;
    }
    for (const auto& e : fs::recursive_directory_iterator(dir, ec)) {
        if (e.path().extension() == ".png") {
            ++n;
        }
    }
    return n;
}

// Custom range, a small size, PNG, a path: typed as a person types them, Tab after each field.
void fillForm(T& t, const std::string& start, const std::string& end, const std::string& path) {
    t.click("Part", exactly(kRender, "Part"))
        .type("start", byId(kRender, "##start"), start)
        .key("Tab", "Tab")
        .type("end", byId(kRender, "##end"), end)
        .key("Tab", "Tab")
        .type("width", byId(kRender, "##width"), "160")
        .key("Tab", "Tab")
        .type("height", byId(kRender, "##height"), "90")
        .key("Tab", "Tab")
        .type("fps", byId(kRender, "##fps"), "12")
        .key("Tab", "Tab")
        .click("PNG frames", exactly(kRender, "PNG frames"))
        .type("path", byId(kRender, "##path"), path)
        .key("Tab", "Tab");
}

} // namespace

void addRenderTests(std::vector<TestDef>& out) {
    {
        T t("render.short-png", "render", "A quarter-second PNG render from the form lands in the project and in Finished files");
        t.screen("Render")
            .component("Render button, Finished files")
            .expect("0.00-0.25 s at 160x90, 12 fps, PNG into renders/e2e-render/: three frames are written there and "
                    "Finished files lists the render")
            .tag("smoke")
            .tag("inputs")
            .step("project", needProject, 20.0)
            .step("go to Render", [](Driver& d) { return goToWorkspace(d, "Render", "render"); })
            .frames("settle", 10);
        fillForm(t, "0", "0.25", "renders/e2e-render/");
        t.capture("render-form-filled")
            .click("Render", exactly(kRender, "Render"))
            .step("the frames land in the project",
                  [](Driver& d) {
                      const fs::path dir = d.projectFile().parent_path() / "renders" / "e2e-render";
                      const int n = pngsIn(dir);
                      if (n >= 3) {
                          return StepResult::done(fmt::format("{} frame(s) in {}", n, dir.string()));
                      }
                      return StepResult::running(fmt::format("{} of 3 frames in {}", n, dir.string()));
                  },
                  180.0)
            .step("Finished files lists it",
                  [](Driver& d) {
                      // A row per file (its title is text, not a control): its Copy path button.
                      if (d.present(exactly(kRender, "Copy path"))) {
                          return StepResult::done();
                      }
                      return StepResult::running("waiting for a row in Finished files");
                  },
                  30.0)
            .capture("render-outputs")
            .check("no error logged", noErrorsLogged);
        out.push_back(t.take());
    }
    {
        T t("render.range-backwards", "render", "A range that ends before it starts starts no render");
        t.screen("Render")
            .component("range inputs")
            .expect("start 2.0, end 1.0: Render does not start a job (nothing is written)")
            .tag("inputs")
            .tag("edge")
            .step("project", needProject, 20.0)
            .step("go to Render", [](Driver& d) { return goToWorkspace(d, "Render", "render"); })
            .frames("settle", 10);
        fillForm(t, "2", "1", "renders/e2e-backwards/");
        t.step("Render (if it is enabled)",
               [](Driver& d) {
                   const Item* b = d.find(exactly(kRender, "Render"));
                   if (b == nullptr) {
                       return StepResult::fail("no Render button");
                   }
                   if (b->disabled) {
                       return StepResult::done("Render is disabled for a backwards range");
                   }
                   return d.click(exactly(kRender, "Render"));
               })
            .frames("give a job time to start", 120)
            .capture("render-range-backwards")
            .check("nothing was written", [](Driver& d) -> std::optional<std::string> {
                std::error_code ec;
                const fs::path dir = d.projectFile().parent_path() / "renders" / "e2e-backwards";
                if (fs::exists(dir, ec)) {
                    return fmt::format("a backwards range still started a render into {}", dir.string());
                }
                return std::nullopt;
            });
        out.push_back(t.take());
    }
}

} // namespace avgen::app::e2e
