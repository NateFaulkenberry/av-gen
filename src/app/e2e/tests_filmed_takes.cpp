// Studio E2E: Settings > Filmed takes (ADR-3296), driven as a person does. The reader's installer is a small script in its
// place that makes a small installation: nothing is downloaded.

#include "app/application.hpp"
#include "app/e2e/tests_common.hpp"
#include "core/hash.hpp"
#include "footage/reader.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace avgen::app::e2e {
namespace {

namespace fs = std::filesystem;
using nlohmann::json;

fs::path readerPlace() { return fs::path(std::getenv("HOME")) / "Film Reader; echo no"; }

json savedAgents() {
    const char* dir = std::getenv("AVGEN_PREFS_DIR");
    std::ifstream in(fs::path(dir != nullptr ? dir : "/nonexistent") / "settings.json");
    const json doc = json::parse(in, nullptr, false);
    return doc.is_object() && doc.contains("claude") && doc["claude"].contains("agents") ? doc["claude"]["agents"] : json::object();
}

StepResult standInInstaller(Driver&) {
    std::error_code ec;
    fs::remove_all(readerPlace(), ec);
    footage::setReaderStandIn(footage::ReaderStandIn{
        {{"w.ckpt", sha256Hex(std::string_view("weights")), 7, false}, {"b.npz", sha256Hex(std::string_view("body!")), 5, true}},
        "set -eu\nD=$1\necho \"@@ downloading w.ckpt\"\nsleep 1\n[ \"$AVGEN_FILM_MOTION_LICENCES\" = agreed ]\n"
        "mkdir -p \"$D/weights\" \"$D/body\" \"$D/env/bin\" \"$D/env/lib/python3/site-packages/gem/inference\"\n"
        "printf weights > \"$D/weights/w.ckpt\"\nprintf 'body!' > \"$D/body/b.npz\"\n"
        ": > \"$D/env/lib/python3/site-packages/gem/inference/body_video.py\"\nln -sf /usr/bin/perl \"$D/env/bin/python\"\n",
        "", ""});
    return StepResult::done();
}

} // namespace

void addFilmedTakesTests(std::vector<TestDef>& out) {
    out.push_back(
        T("regress.filmed-takes-setup", "regress", "Settings > Filmed takes installs the reader only after a person agreed, and can be taken back")
            .screen("Settings > Filmed takes")
            .component("the licences, the agreement, the folder, Install, Stop")
            .expect("Install does nothing until the licences are agreed to and a folder is named; then it installs, says Ready, and "
                    "settings.json names the folder; unticking the agreement takes it out of use")
            .tag("regress")
            .tag("real-input")
            .tag("last")
            .step("an installer that downloads nothing", standInInstaller)
            .key("Cmd+,", "Cmd+,")
            .waitFor("Settings is shown", [](Driver& d) { return d.windowOpen(kSettings); }, "Settings", 3.0)
            .click("Filmed takes", exactly(kSettings, "Filmed takes"))
            .frames("the page", 6)
            .check("it is not set up", [](Driver& d) -> std::optional<std::string> {
                return d.present(exactly(kSettings, "Not set up")) ? std::nullopt : std::optional<std::string>("the page does not say Not set up");
            })
            .type("the folder", byId(kSettings, "##film-folder"), readerPlace().string())
            .key("Enter", "Enter")
            .click("Install, before agreeing", exactly(kSettings, "Install"))
            .frames("a moment", 40)
            .check("nothing was installed", [](Driver&) -> std::optional<std::string> {
                std::error_code ec;
                return fs::exists(readerPlace(), ec) ? std::optional<std::string>("it installed without a yes") : std::nullopt;
            })
            .click("the agreement", exactly(kSettings, "I have read the licences and agree to them"))
            .click("Install", exactly(kSettings, "Install"))
            .waitFor("the folder is saved", [](Driver&) { return savedAgents().value("filmReader", std::string{}) == readerPlace().string() && savedAgents().value("filmReaderAgreed", false); },
                     "settings.json to name the reader", 20.0)
            .waitFor("Ready", [](Driver& d) { return d.present(exactly(kSettings, "Ready")); }, "the page to say Ready", 5.0)
            .check("the tools can use it", [](Driver&) -> std::optional<std::string> {
                return footage::readerFolder() == readerPlace() ? std::nullopt : std::optional<std::string>("the reader's folder is not in use");
            })
            .click("the agreement, taken back", exactly(kSettings, "I have read the licences and agree to them"))
            .waitFor("it is out of use", [](Driver&) { return !savedAgents().value("filmReaderAgreed", true) && footage::readerFolder().empty(); },
                     "the reader to be taken out of use", 5.0)
            .step("back to the real reader", [](Driver&) {
                footage::setReaderStandIn(std::nullopt);
                std::error_code ec;
                fs::remove_all(readerPlace(), ec);
                return StepResult::done();
            })
            .take());
}

} // namespace avgen::app::e2e
