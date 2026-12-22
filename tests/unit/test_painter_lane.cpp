// ADR-3130: the Painter lane's pure parts. The scripts Studio sends are fixed text with the arguments as base64 JSON,
// so nothing an agent passes can become Python; the reply parser; the shared map names; the command line; the tools.

#include "ai/painter_lane.hpp"

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include <regex>
#include <string>

using namespace avgen;
using nlohmann::json;

TEST_CASE("Painter's scripts: fixed text, the arguments only as base64 JSON, never as code", "[ai][art][painter][security]") {
    const std::string hostile = "x'); import os; os.system('touch /tmp/pwned') #\n\"\"\"";
    const json args{{"mesh", hostile}, {"name", hostile}, {"result", "/tmp/r.json"}, {"size", 1024}};
    for (const ai::PainterStep step : {ai::PainterStep::Ready, ai::PainterStep::Create, ai::PainterStep::Bake,
                                       ai::PainterStep::Material, ai::PainterStep::Export, ai::PainterStep::Save,
                                       ai::PainterStep::Close}) {
        INFO(ai::painterStepName(step));
        const std::string script = ai::painterStepScript(step, args);
        CHECK(script.rfind(std::string("# avgen-painter-step: ") + ai::painterStepName(step) + "\n", 0) == 0);
        CHECK(script.find("os.system") == std::string::npos);
        CHECK(script.find(hostile) == std::string::npos);
        CHECK(script.find("/tmp/r.json") == std::string::npos); // even the result path travels as data
        CHECK(script.find(ai::base64Encode(args.dump())) != std::string::npos);
        // The base64 alphabet has no quote: the literal it sits in cannot be closed by any argument.
        CHECK(ai::base64Encode(args.dump()).find('\'') == std::string::npos);
        // Remote scripts run with their own names out of reach of generator expressions (measured: NameError on ARGS).
        CHECK_FALSE(std::regex_search(script, std::regex(R"(\(\s*\w+ for \w+ in )")));
        // Painter is never told to quit itself (application.close() crashes it): Studio ends the process.
        CHECK(script.find("application.close") == std::string::npos);
    }
    // The same arguments, the same script: the text depends on nothing else.
    CHECK(ai::painterStepScript(ai::PainterStep::Bake, args) == ai::painterStepScript(ai::PainterStep::Bake, args));
}

TEST_CASE("base64, the request body and the remote-scripting reply", "[ai][art][painter]") {
    CHECK(ai::base64Encode("") == "");
    CHECK(ai::base64Encode("f") == "Zg==");
    CHECK(ai::base64Encode("fo") == "Zm8=");
    CHECK(ai::base64Encode("foo") == "Zm9v");
    CHECK(ai::base64Encode("foobar") == "Zm9vYmFy");
    CHECK(json::parse(ai::painterRequestBody("print(1)")) == json{{"python", "cHJpbnQoMSk="}});
    CHECK(ai::painterReplyError("null").empty());
    CHECK(ai::painterReplyError("").empty());
    CHECK(ai::painterReplyError(R"({"error": {"description": "NameError: x"}})") == "NameError: x");
    CHECK_FALSE(ai::painterReplyError(R"({"error": "plain"})").empty());
}

TEST_CASE("Painter's command line and its export names", "[ai][art][painter]") {
    const auto argv = ai::painterArgv("/A/Painter", 2048);
    CHECK(argv == std::vector<std::string>{"/A/Painter", "--enable-remote-scripting", "--disable-version-checking",
                                           "--vram-budget", "2048"});
    CHECK(ai::painterArgv("/A/Painter", 10).back() == "512"); // clamped
    CHECK(ai::painterMapForFile("crate_mat_baseColor.png") == "baseColor");
    CHECK(ai::painterMapForFile("crate_mat_occlusionRoughnessMetallic.png") == "orm");
    CHECK(ai::painterMapForFile("crate_mat_normal.png") == "normal");
    CHECK(ai::painterMapForFile("crate_mat_emissive.png") == "emissive");
    CHECK(ai::painterMapForFile("crate_mat_height.png") == "height");
    CHECK(ai::painterMapForFile("crate_mat_opacity.png").empty());
    CHECK(ai::painterMapForFile("normal.png").empty());
}

TEST_CASE("The painter tools: structured arguments only, never code; annotations; text with no development wording",
          "[ai][art][painter][security]") {
    const auto tools = ai::painterToolDefinitions();
    REQUIRE(tools.size() == 2);
    for (const ai::Tool& t : tools) {
        INFO(t.definition.name);
        const json& schema = t.definition.inputSchema;
        CHECK(schema.at("additionalProperties") == false);
        for (const auto& [key, prop] : schema.at("properties").items()) {
            CHECK_FALSE(std::regex_search(key, std::regex("code|script|python|command", std::regex::icase)));
        }
        const std::string text = t.definition.description + schema.dump();
        CHECK_FALSE(std::regex_search(text, std::regex("ADR|/Users/|TODO|stub", std::regex::icase)));
        const ai::PainterToolSpec* spec = ai::findPainterTool(t.definition.name);
        REQUIRE(spec != nullptr);
        CHECK(t.definition.annotations.readOnly == spec->readOnly);
        CHECK(*t.definition.annotations.liveShow == (spec->launchesApp ? ai::LiveShow::Never : ai::LiveShow::Safe));
    }
    CHECK(tools[1].definition.inputSchema.at("required") == json::array({"mesh", "asset"}));
    const ai::AppStatus a = ai::PainterStatus{}.appStatus();
    CHECK(a.app == "painter");
    CHECK(a.window == ai::AppWindow::StudioOwned);
    CHECK(a.needsGpu);
}
