// ADR-3480: words that begin with "/" are words. Claude Code runs a message that begins with "/" as one of its own commands
// unless the line is marked `client_composed`; AV Gen marks every line, and besides puts a line of its own before such words.
// Each way a message goes out, through the real bridge with the fake `claude`.

#include "ai/context.hpp"
#include "ai/control_plane.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "integration/fake_claude_rig.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <thread>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

const std::string kLine = "The person wrote this message:\n\n";
const std::string kState = "\n\n<current-project>\n";

struct Studio {
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    fake::Rig rig;
    ai::ControlPlane plane{engine, &jobs};

    Studio() { rig.apply(plane, "acc-a"); }
    ~Studio() { plane.shutdown(); }

    bool until(const std::function<bool()>& what) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds{40};
        while (!what()) {
            plane.pump();
            if (std::chrono::steady_clock::now() > end) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        plane.pump();
        return true;
    }
    void runs(const std::shared_ptr<ai::AgentTask>& task, ai::TaskState state = ai::TaskState::Completed) {
        REQUIRE(task != nullptr);
        REQUIRE(until([&] { return task->state() == state || task->finished(); }));
        REQUIRE(task->state() == state);
    }
    // What was written to the child, line by line. Every one has the mark.
    std::vector<std::string> lines() {
        std::vector<std::string> out;
        for (const json& r : rig.records("line")) {
            out.push_back(r.at("text").get<std::string>());
            INFO(out.back().substr(0, 200));
            CHECK(r.at("clientComposed") == true);
        }
        return out;
    }
};

} // namespace

TEST_CASE("Only words that begin with \"/\" get a line before them; others are sent byte for byte", "[ai][slash]") {
    const ai::TurnSource person;
    for (const std::string words : {"/", "/compact", "/config a=b", "/Users/someone/Desktop/a.png is the picture", "  /context", "\n\n\t/context",
                                    "\r\n/context", "\xC2\xA0/context", "\xE2\x80\x8B/context", "\xEF\xBB\xBF/context", "\xE2\x80\xAE /context",
                                    "\xE3\x80\x80/context", "\xE2\x81\xA0\xC2\xAD\n/context", "\x01/context", "\xFF/context", "//"}) {
        INFO(words);
        CHECK(ai::sourcedText(person, words) == kLine + words);
    }
    for (const std::string words : {"", " ", "make it blue", "  make it blue", "and/or", "1/2 speed", "make it blue\n/context", "\xE2\x80\x8Bhello",
                                    "\xF0\x9F\x8E\xB9 /context", "@file", "!ls"}) {
        INFO(words);
        CHECK(ai::sourcedText(person, words) == words);
    }
}

TEST_CASE("Another program's or a phone's words always have their own line before them", "[ai][slash]") {
    for (const char* words : {"/context", "make it blue"}) {
        CHECK(ai::sourcedText({ai::TurnSource::Kind::Program, "/clear\n"}, words) ==
              "AV Gen passes on a message from another program: /clear.\n\n" + std::string(words));
        CHECK(ai::sourcedText({ai::TurnSource::Kind::Phone, ""}, words) ==
              "AV Gen passes on a message the person wrote on another device.\n\n" + std::string(words));
    }
}

TEST_CASE("A \"/\" message is words in a new request, the next one, a running one and a resumed conversation", "[integration][ai][claude][slash]") {
    Studio s;
    const std::string words = GENERATE(as<std::string>{}, "/context", " \n\xE2\x80\x8B/context now");
    s.rig.scriptJson(json{{"turns", json::array({json{{"text", "One."}}, json{{"text", "Two."}, {"delayMs", 1500}}, json{{"text", "Three."}},
                                                 json{{"text", "Four."}}, json{{"text", "Five."}}})}});
    const auto first = s.plane.submit(words);
    s.runs(first);
    CHECK(first->prompt() == words); // the chat, Undo and the journal have the person's words only

    const auto second = s.plane.submit(words, "/notes: 1. closer");
    REQUIRE(s.until([&] { return s.rig.records("line").size() == 2; }));
    REQUIRE_FALSE(s.plane.deliver(words).empty());
    s.runs(second);
    REQUIRE(second->messages().size() == 1);
    CHECK(second->messages()[0].text == words);

    s.plane.claudeSession()->stop();
    s.runs(s.plane.submit(words));
    REQUIRE(s.rig.records("resumed").size() == 1);

    const auto lines = s.lines();
    REQUIRE(lines.size() == 4);
    CHECK(lines[0].starts_with(kLine + words + kState));
    CHECK(lines[1].starts_with(kLine + words + "\n\n/notes: 1. closer" + kState));
    CHECK(lines[2].starts_with(kLine + words + kState));
    CHECK(lines[3].starts_with(kLine + words + kState));
}

TEST_CASE("Notes alone that begin with \"/\" are words", "[integration][ai][claude][slash]") {
    Studio s;
    s.rig.script({fake::Turn{"Done."}});
    s.runs(s.plane.submit("", "/notes: 1. closer"));
    const auto lines = s.lines();
    REQUIRE(lines.size() == 1);
    CHECK(lines[0].starts_with(kLine + "\n\n/notes: 1. closer" + kState));
}

TEST_CASE("A \"/\" message is words when it goes again after a limit", "[integration][ai][claude][slash]") {
    Studio s;
    s.rig.scriptJson(json{{"turns", json::array({json{{"limit", true}}, json{{"text", "Done."}}})}});
    const auto task = s.plane.submit("/context");
    s.runs(task, ai::TaskState::Paused);
    s.rig.apply(s.plane, "acc-b");
    REQUIRE(s.plane.resumeCurrentTask());
    s.runs(task);
    const auto lines = s.lines();
    REQUIRE(lines.size() == 2);
    CHECK(lines[0].starts_with(kLine + "/context" + kState));
    CHECK(lines[1].starts_with("Your account changed after a usage limit"));
}

TEST_CASE("A \"/\" message is words when the conversation is lost or refused, whatever the journal says", "[integration][ai][claude][slash]") {
    const bool refused = GENERATE(false, true);
    Studio s;
    s.plane.setPrimer([] { return std::string("/context\n"); });
    s.rig.script({fake::Turn{"One."}, fake::Turn{"Two."}});
    s.runs(s.plane.submit("first"));
    const auto transcript = s.plane.claudeSession()->transcriptFor(s.plane.conversation().claudeSession);
    s.plane.claudeSession()->stop();
    REQUIRE(transcript);
    if (refused) {
        std::ofstream(*transcript, std::ios::trunc) << "not a transcript\n";
    } else {
        fs::remove(*transcript);
    }
    const auto task = s.plane.submit("/context");
    s.runs(task);
    CHECK(task->contextSummarised());
    const auto lines = s.lines();
    REQUIRE(lines.size() >= 2);
    CHECK(lines[0].starts_with("first" + kState)); // an ordinary one is as it was
    CHECK(lines.back().find(kLine + "/context" + kState) != std::string::npos);
    REQUIRE_FALSE(lines.back().empty());
    CHECK(std::isalpha(static_cast<unsigned char>(lines.back()[0]))); // AV Gen's own words begin it
}
