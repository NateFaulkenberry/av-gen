// Everything a person reads is in American spelling, and what is typed the British way still finds it (owner, 1 Jan 2027).

#include "ai/agent_roles.hpp"
#include "ai/context.hpp"
#include "core/american.hpp"
#include "help/search.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdio>
#include <string>
#include <sys/wait.h>

using namespace avgen;

namespace {

// What a tool of this repository says, and how it ended.
std::pair<int, std::string> python(const std::string& script) {
    const std::string line = "PYTHONDONTWRITEBYTECODE=1 python3 '" + std::string(AVGEN_SOURCE_DIR) + "/tools/ci/" + script + "' 2>&1";
    FILE* pipe = popen(line.c_str(), "r");
    REQUIRE(pipe != nullptr);
    std::string said;
    std::array<char, 4096> part{};
    while (fgets(part.data(), static_cast<int>(part.size()), pipe) != nullptr) {
        said += part.data();
    }
    const int status = pclose(pipe);
    return {WIFEXITED(status) ? WEXITSTATUS(status) : -1, said};
}

} // namespace

TEST_CASE("Every text a person reads is in American spelling", "[american]") {
    const auto [ended, said] = python("american.py");
    INFO(said);
    CHECK(ended == 0);
}

TEST_CASE("The spelling tool leaves what a program reads alone", "[american]") {
    const auto [ended, said] = python("test_american.py");
    INFO(said);
    CHECK(ended == 0);
}

TEST_CASE("A word spelled the British way becomes the American one", "[american]") {
    CHECK(american("Colour of the centre") == "color of the center");
    CHECK(american("licences, uncoloured") == "licenses, uncolored");
    CHECK(american("organise minimised optimisation") == "organize minimized optimization");
    CHECK(american("noise precise exercise otherwise raised revised") == "noise precise exercise otherwise raised revised");
    CHECK(american("diameter parameters color") == "diameter parameters color");
    CHECK(american("").empty());
    CHECK(americanName("Tilt shift Centre, HDR colour, tileMetres") == "Tilt shift Center, HDR color, tileMetres");
}

TEST_CASE("A search finds a name in either spelling", "[american]") {
    CHECK(foundIn("Base color", "colour"));
    CHECK(foundIn("Base Color", "base COLOUR"));
    CHECK(foundIn("Colour wash", "colour")); // a person's own name for it
    CHECK(foundIn("anything", ""));
    CHECK_FALSE(foundIn("Base color", "grey"));
}

TEST_CASE("Help finds a page by the British word", "[american][help]") {
    for (const auto& [british, us] : {std::pair{"colours", "color"}, {"centre", "center"}, {"analysing", "analyzing"}, {"behaviour", "behavior"},
                                      {"licence", "licenses"}, {"greyed", "grayed"}, {"metres", "meter"}, {"cancelled", "canceled"}}) {
        INFO(british);
        CHECK(help::foldToken(british) == help::foldToken(us));
    }
}

TEST_CASE("Every agent is told to write American English", "[american][ai]") {
    CHECK(ai::claudeRoleText().find("American English") != std::string::npos);
    for (const ai::AgentRole& role : ai::defaultAgentRoles()) {
        INFO(role.name);
        CHECK(role.prompt.find("American English") != std::string::npos);
    }
}
