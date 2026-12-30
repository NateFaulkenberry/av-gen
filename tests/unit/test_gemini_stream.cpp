// ADR-3400: agy's lines as the events the control plane knows. The recordings are of agy 1.6.5, with paths and ids replaced.

#include "ai/gemini_stream.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace avgen;
using nlohmann::json;
using ai::StreamEvent;
using ai::StreamKind;

namespace {

std::vector<StreamEvent> replay(const char* name, std::vector<std::string> messages) {
    const std::filesystem::path file = std::filesystem::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "agy" / name;
    std::ifstream in(file);
    REQUIRE(in.good());
    ai::GeminiStreamReader reader;
    for (std::string& m : messages) {
        reader.wrote(std::move(m));
    }
    std::vector<StreamEvent> out;
    for (std::string line; std::getline(in, line);) {
        for (StreamEvent& e : reader.read(line)) {
            CHECK(e.kind != StreamKind::Invalid);
            out.push_back(std::move(e));
        }
    }
    return out;
}

std::vector<const StreamEvent*> of(const std::vector<StreamEvent>& all, StreamKind kind) {
    std::vector<const StreamEvent*> out;
    for (const StreamEvent& e : all) {
        if (e.kind == kind) {
            out.push_back(&e);
        }
    }
    return out;
}

// Every tool that was told has one answer after it, and no answer is to something not told.
void toolsMatch(const std::vector<StreamEvent>& all) {
    std::vector<std::string> open;
    std::size_t told = 0;
    for (const StreamEvent& e : all) {
        for (const auto& t : e.toolUses) {
            CHECK(std::find(open.begin(), open.end(), t.id) == open.end());
            open.push_back(t.id);
            ++told;
        }
        for (const auto& r : e.toolResults) {
            const auto it = std::find(open.begin(), open.end(), r.toolUseId);
            REQUIRE(it != open.end());
            open.erase(it);
        }
    }
    CHECK(told > 0);
    CHECK(open.empty());
}

} // namespace

TEST_CASE("agy's recorded turns: messages in order, tools, refusals and what each turn cost", "[ai][gemini][adr3400]") {
    const auto all = replay("hook-denied-read-and-search.jsonl", {"m1", "m2", "m3"});
    toolsMatch(all);
    REQUIRE(all.front().kind == StreamKind::Init);
    CHECK(all.front().model == "gemini-helium-low");
    CHECK_FALSE(all.front().sessionId.empty());
    const auto read = of(all, StreamKind::UserMessage);
    REQUIRE(read.size() == 3);
    CHECK(read[0]->uuid == "m1");
    CHECK(read[2]->uuid == "m3");
    const auto results = of(all, StreamKind::Result);
    REQUIRE(results.size() == 4);
    CHECK(results[1]->resultText == "STUDIO BANANA\n");
    CHECK(results[1]->userMessageUuids == std::vector<std::string>{"m2"});
    // agy counts from the start; a turn is told its own: 14166 - 10190.
    CHECK(results[0]->usage.inputTokens == 10190);
    CHECK(results[1]->usage.inputTokens == 3976);
    CHECK(results[1]->usage.outputTokens == 19);
    CHECK_FALSE(results[1]->isError);
    // The last is the interrupt, with no turn running.
    CHECK(results[3]->isError);
    CHECK(results[3]->subtype == "interrupted");
    CHECK(results[3]->userMessageUuids.empty());
    CHECK(results[3]->usage.inputTokens == 0);
    const auto answers = of(all, StreamKind::ToolResults);
    REQUIRE(answers.size() >= 2);
    CHECK_FALSE(answers[0]->toolResults[0].isError);
    CHECK(answers[1]->toolResults[0].isError);
    CHECK(answers[1]->toolResults[0].content.get<std::string>().find("AV Gen keeps that place closed.") != std::string::npos);
}

TEST_CASE("agy's recorded tool call: AV Gen's own tools have the names the rest of Studio uses", "[ai][gemini][adr3400]") {
    const auto all = replay("tool-call-message-while-working-interrupt.jsonl", {"m1", "m2", "m3"});
    toolsMatch(all);
    bool ours = false;
    bool file = false;
    for (const StreamEvent& e : all) {
        for (const auto& t : e.toolUses) {
            ours = ours || t.name == "mcp__avgen__slow_render";
            file = file || t.name == "Read";
        }
    }
    CHECK(ours);
    CHECK(file);
    const auto results = of(all, StreamKind::Result);
    REQUIRE(results.size() == 3);
    CHECK(results[1]->userMessageUuids == std::vector<std::string>{"m2"}); // sent while the first worked, read after it
    CHECK(results[2]->subtype == "interrupted");
    CHECK(results[2]->userMessageUuids == std::vector<std::string>{"m3"});
}

TEST_CASE("agy's recorded read that no rule allows: the turn ends with no words and says what was refused", "[ai][gemini][adr3400]") {
    const auto all = replay("soft-denied-read.jsonl", {"m1"});
    const auto results = of(all, StreamKind::Result);
    REQUIRE(results.size() == 1);
    CHECK_FALSE(results[0]->isError);
    CHECK(results[0]->resultText.empty());
    REQUIRE(results[0]->permissionDenials.size() == 1);
    CHECK(results[0]->permissionDenials[0].at("action") == "read_file");
}

TEST_CASE("agy's recorded resume and picture turns read to their end", "[ai][gemini][adr3400]") {
    const auto resumed = replay("resumed-other-model.jsonl", {"m1"});
    CHECK(resumed.front().model == "gemini-4-hydrogen-low");
    CHECK(of(resumed, StreamKind::Result).size() == 1);
    CHECK(of(resumed, StreamKind::UserMessage).size() == 1);
    toolsMatch(resumed);
    toolsMatch(replay("picture-from-a-tool.jsonl", {"m1"}));
}

TEST_CASE("Lines that are not agy's are said to be so, and new kinds are passed over", "[ai][gemini][adr3400]") {
    ai::GeminiStreamReader reader;
    for (const char* bad : {"", "hello", "[]", "3", "{}", R"({"event":7})", R"({"event":"init"})", R"({"event":"init","init":[]})",
                            R"({"event":"init","init":{"model":"m"}})", R"({"event":"result","result":"x"})"}) {
        INFO(bad);
        const auto events = reader.read(bad);
        REQUIRE(events.size() == 1);
        CHECK(events[0].kind == StreamKind::Invalid);
    }
    for (const char* unknown : {R"({"event":"news"})", R"({"event":"step_update","step_update":{"step_type":"dream","state":"DONE"}})",
                                R"({"event":"step_update","step_update":{}})"}) {
        INFO(unknown);
        CHECK(reader.read(unknown).empty());
    }
    CHECK(json::parse(ai::geminiUserLine("a \"b\"\n/c")) == json{{"event", "user"}, {"message", {{"content", "a \"b\"\n/c"}}}});
    CHECK(ai::geminiUserLine("x").ends_with("}\n"));
}
