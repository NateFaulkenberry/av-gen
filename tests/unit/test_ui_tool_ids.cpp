// ADR-2261: Studio names Session tools through a generated header, so a misspelt or retired tool is a compile error.
// These tests keep the header honest: it is what the engine's registry generates today (run tools/gen_api.sh when this
// fails), every tool has exactly one constant, and the UI accepts the API level it was written for and no other.

#include "api/describe.hpp"
#include "api/version.hpp"
#include "ui/session/api_level.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/session/tool_ids_gen.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>

namespace api = avgen::api;
namespace us = avgen::ui::session;

namespace {
std::string readFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}
} // namespace

TEST_CASE("The committed tool ids are what the engine's registry generates", "[ui][session][catalogue]") {
    const std::string generated = us::renderToolIdsHeader(api::toolCatalogue(api::makeCatalogueRegistry()));
    INFO("src/ui/session/tool_ids.gen.hpp is stale: run tools/gen_api.sh and commit the result");
    CHECK(readFile(std::filesystem::path(AVGEN_SOURCE_DIR) / us::kToolIdsHeaderPath) == generated);
}

TEST_CASE("Every registered tool has one ToolId, with the catalogue's class and flags", "[ui][session][catalogue]") {
    const nlohmann::json catalogue = api::toolCatalogue(api::makeCatalogueRegistry());
    REQUIRE(us::tool::kAll.size() == catalogue.at("tools").size());
    std::set<std::string_view> names;
    for (const us::ToolId& t : us::tool::kAll) {
        CHECK(names.insert(t.name).second);
    }
    for (const nlohmann::json& t : catalogue.at("tools")) {
        const std::string name = t.at("name").get<std::string>();
        INFO(name);
        const auto it = std::find_if(us::tool::kAll.begin(), us::tool::kAll.end(),
                                     [&](const us::ToolId& id) { return id.name == name; });
        REQUIRE(it != us::tool::kAll.end());
        CHECK(us::execClassName(it->execClass) == t.at("annotations").at("executionClass").get<std::string>());
        CHECK(it->readOnly == t.at("annotations").at("readOnly").get<bool>());
        CHECK(it->mutatesProject == t.at("annotations").at("mutatesProject").get<bool>());
        CHECK(it->hasOutputSchema == t.contains("outputSchema"));
        CHECK(it->domain == t.at("domain").get<std::string>());
    }
    // The spelling a panel uses is the wire name.
    CHECK(us::tool::parameter_set.name == "parameter.set");
    CHECK(us::tool::session_info.readOnly);
    CHECK(us::toolConstantName("capability.list_tools") == "capability_list_tools");
}

TEST_CASE("The UI accepts the API level it was written for, and refuses the others with a reason", "[ui][session]") {
    CHECK(us::tool::kCatalogueApiLevel == api::kApiLevel);
    CHECK(us::checkApiLevel(api::kApiLevel).accepted);
    CHECK(us::checkApiLevel(api::kApiLevel).message.empty());
    // Studio is written for level 4 now; level 3 is refused, with a reason naming it (no compatibility shims).
    CHECK(api::kApiLevel == 4);
    const us::ApiLevelCheck three = us::checkApiLevel(3);
    CHECK_FALSE(three.accepted);
    CHECK(three.message.find("level 3") != std::string::npos);
    CHECK_FALSE(us::checkApiLevel(2).accepted);
    CHECK_FALSE(us::checkApiLevel(5).accepted);
}
