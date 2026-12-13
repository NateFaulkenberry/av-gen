// ADR-2277: the Create workspace's journal. What is checked: records round-trip; the fold supersedes by id; the reader
// is tolerant (a torn last line, a broken line, a newer version, an unknown type and an orphan outcome are counted,
// never fatal, and never lose the good records around them); an append after a torn line never fuses with it; a
// missing journal is an empty one; and an outcome is the copy it was given, unknown fields kept.

#include "app/workspace_journal.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <fstream>
#include <sstream>
#include <unistd.h>

using namespace avgen::app;
using nlohmann::json;

namespace {

std::filesystem::path scratchFolder(const char* label) {
    const auto p = std::filesystem::temp_directory_path() /
                   ("avgen-journal-" + std::string(label) + "-" + std::to_string(::getpid()));
    std::filesystem::remove_all(p);
    std::filesystem::create_directories(p);
    return p;
}

std::string slurp(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

JournalIteration iteration(std::string id, int n, std::string request) {
    JournalIteration it;
    it.id = std::move(id);
    it.n = n;
    it.request = std::move(request);
    it.at = "2026-11-27T10:00:00Z";
    return it;
}

JournalOutcome outcome(std::string iterationId, std::string state, std::vector<std::string> changed = {}) {
    JournalOutcome o;
    o.iteration = std::move(iterationId);
    o.state = std::move(state);
    o.summary = "did it";
    o.toolCalls = 3;
    o.modelTurns = 2;
    o.changedTargets = std::move(changed);
    o.at = "2026-11-27T10:00:05Z";
    return o;
}

std::string line(const json& j) { return j.dump() + "\n"; }

} // namespace

TEST_CASE("Journal records round-trip through the fold", "[ui][create][journal]") {
    std::string text;
    text += line(iterationRecord(iteration("s-1/task-1", 1, "Make the fog breathe")));
    JournalOutcome o = outcome("s-1/task-1", "completed", {"scene/volumeDensity", "scene/keyLight"});
    o.tokensIn = 1200;
    o.tokensOut = 310;
    text += line(outcomeRecord(o));
    const JournalState s = foldJournal(text);
    REQUIRE(s.iterations.size() == 1);
    const JournalIteration& it = s.iterations.front();
    CHECK(it.id == "s-1/task-1");
    CHECK(it.n == 1);
    CHECK(it.request == "Make the fog breathe");
    REQUIRE(it.outcome);
    CHECK(it.outcome->state == "completed");
    CHECK(it.outcome->summary == "did it");
    CHECK(it.outcome->toolCalls == 3);
    CHECK(it.outcome->modelTurns == 2);
    CHECK(it.outcome->changedTargets == std::vector<std::string>{"scene/volumeDensity", "scene/keyLight"});
    CHECK(it.outcome->tokensIn == 1200u);
    CHECK(it.outcome->tokensOut == 310u);
    CHECK(s.report.records == 2);
    CHECK(s.report.skipped() == 0);
    CHECK(s.lastNumber() == 1);
}

TEST_CASE("The outcome record carries the whole affected block, and a reopened journal reads it back (U-8)",
          "[ui][create][journal][u8]") {
    const json affected = {{"parameters", {{"changed", {"scene/fog"}}, {"added", json::array()}, {"removed", json::array()}}},
                           {"nodes", {{"added", {"Glow"}}, {"removed", json::array()}, {"changed", json::array()}}},
                           {"routes", {{"added", {{{"source", "audio.bass"}, {"target", "scene/fog"}}}}}},
                           {"files", {{"created", {"models/heart.glb"}}}},
                           {"jobs", {"s-1/job-5"}}};
    JournalOutcome o = outcome("s-1/task-1", "completed", {"scene/fog"});
    o.affected = affected;
    std::string text = line(iterationRecord(iteration("s-1/task-1", 1, "grow a glow"))) + line(outcomeRecord(o));
    const JournalState s = foldJournal(text);
    REQUIRE(s.iterations.size() == 1);
    REQUIRE(s.iterations.front().outcome);
    CHECK(s.iterations.front().outcome->affected == affected); // nodes, routes, files and the job ids too
    // No block, no member: an outcome that committed nothing writes none.
    CHECK_FALSE(outcomeRecord(outcome("s-1/task-2", "failed"))["transaction"].contains("affected"));
}

TEST_CASE("The outcome record keeps the transaction block's shape and fields it does not know", "[ui][create][journal]") {
    const json rec = outcomeRecord(outcome("s-1/task-1", "failed", {"a/b"}));
    CHECK(rec["v"] == kJournalVersion);
    CHECK(rec["type"] == "outcome");
    CHECK(rec["transaction"]["changedTargets"] == json::array({"a/b"}));
    CHECK_FALSE(rec.contains("usage")); // no usage reported: none written, never a computed zero
    // A newer writer's fields (level 3's `affected`, job ids) survive a read and a re-write.
    json newer = rec;
    newer["transaction"]["affected"] = {{"nodes", {{"added", {"Glow"}}}}};
    newer["jobs"] = json::array({"s-1/job-5"});
    const auto parsed = parseOutcome(newer);
    REQUIRE(parsed);
    const json again = outcomeRecord(*parsed);
    CHECK(again["transaction"]["affected"] == newer["transaction"]["affected"]);
    CHECK(again["jobs"] == newer["jobs"]);
}

TEST_CASE("A later record supersedes an earlier one with the same id", "[ui][create][journal]") {
    std::string text;
    text += line(iterationRecord(iteration("s-1/task-1", 1, "first wording")));
    text += line(iterationRecord(iteration("s-1/task-2", 2, "another")));
    text += line(outcomeRecord(outcome("s-1/task-1", "failed")));
    text += line(outcomeRecord(outcome("s-1/task-1", "completed")));
    text += line(iterationRecord(iteration("s-1/task-1", 1, "second wording")));
    const JournalState s = foldJournal(text);
    REQUIRE(s.iterations.size() == 2);
    CHECK(s.iterations[0].id == "s-1/task-1"); // keeps the order ids first appeared in
    CHECK(s.iterations[0].request == "second wording");
    REQUIRE(s.iterations[0].outcome);
    CHECK(s.iterations[0].outcome->state == "completed"); // the restated iteration keeps its outcome
    CHECK_FALSE(s.iterations[1].outcome);
    CHECK(s.lastNumber() == 2);
}

TEST_CASE("The reader is tolerant: what it cannot read is counted, and the rest still reads", "[ui][create][journal]") {
    std::string text;
    text += line(iterationRecord(iteration("s-1/task-1", 1, "one")));
    text += "{this is not json\n";                                                   // broken mid-file
    text += line(json{{"v", 99}, {"type", "iteration"}, {"id", "s-9/task-1"}, {"n", 9}}); // newer version
    text += line(json{{"v", 1}, {"type", "usage"}, {"id", "u-1"}});                    // a record type from a later build
    text += line(json{{"v", 1}, {"type", "iteration"}});                              // no id
    text += line(json{{"type", "iteration"}, {"id", "x"}});                           // no version
    text += line(outcomeRecord(outcome("s-0/task-7", "completed")));                  // orphan
    text += "\n   \n";                                                                // blank lines are nothing
    text += line(iterationRecord(iteration("s-1/task-2", 2, "two")));
    text += R"({"v":1,"type":"outcome","iteration":"s-1/task-2","sta)";              // torn: no newline
    const JournalState s = foldJournal(text);
    REQUIRE(s.iterations.size() == 2);
    CHECK(s.iterations[0].request == "one");
    CHECK(s.iterations[1].request == "two");
    CHECK_FALSE(s.iterations[1].outcome);
    CHECK(s.report.torn == 1);
    CHECK(s.report.invalid == 3);
    CHECK(s.report.newerVersion == 1);
    CHECK(s.report.unknownType == 1);
    CHECK(s.report.orphanOutcomes == 1);
    CHECK(s.report.skipped() == 7);
    CHECK(s.report.lines == 9);
}

TEST_CASE("Appending creates the studio folder, and never fuses a record with a torn line", "[ui][create][journal]") {
    const auto folder = scratchFolder("append");
    const auto file = journalPath(folder);
    CHECK(file == folder / ".avgen" / "studio" / "journal.jsonl");
    CHECK(journalPath({}).empty());

    // Missing: an empty journal, not an error.
    auto none = readJournal(file);
    REQUIRE(none);
    CHECK(none->iterations.empty());

    REQUIRE(appendJournalRecord(file, iterationRecord(iteration("s-1/task-1", 1, "one"))));
    // A crash mid-write leaves half a line.
    {
        std::ofstream out(file, std::ios::binary | std::ios::app);
        out << R"({"v":1,"type":"outcome","itera)";
    }
    REQUIRE(appendJournalRecord(file, iterationRecord(iteration("s-1/task-2", 2, "two"))));
    const std::string text = slurp(file);
    CHECK(text.back() == '\n');
    auto read = readJournal(file);
    REQUIRE(read);
    REQUIRE(read->iterations.size() == 2);
    CHECK(read->iterations[1].request == "two");
    CHECK(read->report.invalid == 1); // the torn line, now terminated, is a broken line like any other
    std::filesystem::remove_all(folder);
}

TEST_CASE("Journal times and run tokens are UTC and fixed-width", "[ui][create][journal]") {
    using namespace std::chrono;
    const system_clock::time_point t = sys_days{year{2026} / 11 / 27} + hours{9} + minutes{5} + seconds{7};
    CHECK(journalTime(t) == "2026-11-27T09:05:07Z");
    CHECK(journalRunToken(t, 4711) == "s-20261127T090507Z-4711");
}

TEST_CASE("The journal primer briefs a new Claude session, newest requests kept under the cap", "[app][journal][u20][oq6]") {
    JournalState j;
    for (int i = 1; i <= 30; ++i) {
        JournalIteration it;
        it.id = "s/" + std::to_string(i);
        it.n = i;
        it.request = "request number " + std::to_string(i);
        JournalOutcome o;
        o.iteration = it.id;
        o.state = i == 30 ? "failed" : "completed";
        o.summary = "did thing " + std::to_string(i);
        o.error = i == 30 ? "it broke" : "";
        o.rolledBack = i == 30;
        o.changedTargets = {"scene/fog", "orb/scale"};
        it.outcome = o;
        j.iterations.push_back(it);
    }
    JournalIteration open;
    open.id = "s/31";
    open.n = 31;
    open.request = "still running";
    j.iterations.push_back(open);

    const std::string all = journalPrimer(j, 100000);
    CHECK(all.find("#1 request: request number 1\n") == 0);
    CHECK(all.find("outcome: completed -- did thing 1") != std::string::npos);
    CHECK(all.find("changed: scene/fog, orb/scale") != std::string::npos);
    CHECK(all.find("outcome: failed (rolled back) -- did thing 30") != std::string::npos);
    CHECK(all.find("error: it broke") != std::string::npos);
    CHECK(all.find("#31 request: still running\n   outcome: not recorded") != std::string::npos);

    const std::string capped = journalPrimer(j, 600);
    CHECK(capped.size() <= 600 + 40);
    CHECK(capped.rfind("(", 0) == 0); // it says how many were left out, first
    CHECK(capped.find(" earlier request(s) omitted)\n") != std::string::npos);
    CHECK(capped.find("still running") != std::string::npos);  // the newest stay
    CHECK(capped.find("request number 1\n") == std::string::npos); // the oldest go first
    CHECK(journalPrimer(JournalState{}, 1000).empty());
}

TEST_CASE("Message records round-trip, supersede by id, and an unknown role is counted, not read",
          "[ui][create][journal]") {
    JournalMessage person;
    person.id = "s-1/task-1/p1";
    person.iteration = "s-1/task-1";
    person.role = "person";
    person.text = "Make the fog breathe\nwith the bass";
    person.at = "2026-11-30T10:00:00Z";
    JournalMessage reply = person;
    reply.id = "s-1/task-1/o";
    reply.role = "orchestrator";
    reply.text = "I routed the bass to the fog's density.";
    json restated = messageRecord(reply);
    restated["text"] = "Restated.";
    json badRole = messageRecord(person);
    badRole["id"] = "s-1/task-1/p9";
    badRole["role"] = "narrator";

    const std::string text = line(iterationRecord(iteration("s-1/task-1", 1, "Make the fog breathe"))) +
                             line(messageRecord(person)) + line(messageRecord(reply)) + line(restated) + line(badRole);
    const JournalState s = foldJournal(text);
    REQUIRE(s.messages.size() == 2);
    CHECK(s.messages[0].text == person.text); // verbatim, newlines kept
    CHECK(s.messages[0].role == "person");
    CHECK(s.messages[0].iteration == "s-1/task-1");
    CHECK(s.messages[1].text == "Restated."); // the later record with the same id wins
    CHECK(s.report.invalid == 1);
    CHECK(s.report.unknownType == 0);
    CHECK(s.iterations.size() == 1);
    const auto bare = parseMessage(json{{"type", "message"}, {"id", "x"}, {"role", "person"}});
    REQUIRE(bare.has_value());
    CHECK(bare->text.empty()); // an empty message is still a message
    CHECK_FALSE(parseMessage(json{{"type", "outcome"}}).has_value());
}

// ADR-2600: the first real-account run aborted the app at a note on a result: the card the note named had been freed (the
// demo driver held a pointer into a temporary), so its strings were garbage, and a strict `dump()` threw a json type_error
// (316, invalid UTF-8) out of the frame. A record with text that is not UTF-8 is written, with U+FFFD for the bad bytes,
// and the journal stays readable.
TEST_CASE("A note whose strings are not UTF-8 is journaled with replacement characters, not thrown", "[journal][create][ui]") {
    const auto dir = scratchFolder("badutf8");
    const auto file = dir / "journal.jsonl";
    JournalNote n;
    n.id = "s-1/n1";
    n.kind = "region";
    n.source = "result";
    n.text = "the rings read as black slabs";
    n.outputJob = "agent:s-1/task-1/toolu_01:art/preview/tide_hoop.png";
    n.outputFile = std::string("/p/art/preview/tide_hoop") + "\xe9\xff\xc3" + ".png"; // Latin-1, a stray byte, a cut sequence
    n.outputSha = "00198f221a7a88d54d951c45c6eb8c97aae15675936a494cfd0c2218a768c817";
    n.iteration = "s-1/task-1";
    n.at = "2026-12-13T10:10:25Z";
    const json record = noteRecord(n);
    REQUIRE_THROWS_AS(record.dump(), json::type_error); // what the append did before
    REQUIRE_NOTHROW(appendJournalRecord(file, record));
    const auto read = readJournal(file);
    REQUIRE(read);
    REQUIRE(read->notes.size() == 1);
    CHECK(read->notes[0].text == "the rings read as black slabs");
    CHECK(read->notes[0].outputFile.find("\xef\xbf\xbd") != std::string::npos);
    std::filesystem::remove_all(dir);
}
