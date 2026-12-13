// ADR-2651 (the Create chat): a question is answered as chat; only a change makes an iteration. What is checked:
//   - a turn that ended Done having changed nothing (no target, no affected node, route or file, no render job, no
//     agent) is conversation; a change, a render, an agent's work, a failure, a stop or a rollback makes it an iteration;
//   - the thread shows a conversation turn as the person's words and the reply, with no section and no number;
//   - numbering skips conversation turns, and the newest iteration (what notes are made on) is the newest work;
//   - the header says "Ready", not "Iteration n · Done", after a reply.

#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_results_logic.hpp"
#include "ui/workspace/create_thread_logic.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace avgen;
using namespace avgen::ui::workspace;

namespace {

app::JournalIteration turn(std::string id, int n, std::string request, std::string state = "completed") {
    app::JournalIteration it;
    it.id = std::move(id);
    it.n = n;
    it.request = std::move(request);
    it.at = "2026-12-13T10:00:00Z";
    app::JournalOutcome o;
    o.iteration = it.id;
    o.state = std::move(state);
    o.at = "2026-12-13T10:01:00Z";
    it.outcome = o;
    return it;
}

app::JournalMessage say(const std::string& iteration, const std::string& role, std::string text) {
    app::JournalMessage m;
    m.iteration = iteration;
    m.id = role == "person" ? personMessageId(iteration, 1) : orchestratorMessageId(iteration);
    m.role = role;
    m.text = std::move(text);
    m.at = "2026-12-13T10:00:30Z";
    return m;
}

Iteration fromJournal(const app::JournalIteration& j) {
    Iteration it;
    it.id = j.id;
    it.n = j.n;
    it.request = j.request;
    it.outcome = j.outcome;
    return it;
}

} // namespace

TEST_CASE("A turn that changed nothing is conversation; a change, a render or an agent makes an iteration",
          "[ui][create][chat][adr2651]") {
    CHECK(isConversation(fromJournal(turn("r/t1", 1, "howd it go"))));

    app::JournalIteration changed = turn("r/t2", 1, "make the fog thicker");
    changed.outcome->changedTargets = {"scene/fogDensity"};
    CHECK_FALSE(isConversation(fromJournal(changed)));

    app::JournalIteration rendered = turn("r/t3", 1, "show me the chorus");
    rendered.outcome->affected = nlohmann::json{{"jobs", nlohmann::json::array({"job-7"})}};
    CHECK_FALSE(isConversation(fromJournal(rendered)));

    app::JournalIteration routed = turn("r/t4", 1, "wire the bass to the fog");
    routed.outcome->affected =
        nlohmann::json{{"routes", {{"added", nlohmann::json::array({{{"source", "audio.bass"}, {"target", "scene/fog"}}})}}}};
    CHECK_FALSE(isConversation(fromJournal(routed)));

    app::JournalIteration delegated = turn("r/t5", 1, "build an obelisk");
    delegated.outcome->byAgent = nlohmann::json{{"avgen", {{"toolCalls", 2}}}, {"art", {{"toolCalls", 5}}}};
    CHECK_FALSE(isConversation(fromJournal(delegated)));
    // The orchestrator's own read-only calls do not make it work.
    app::JournalIteration looked = turn("r/t6", 1, "what is in the scene?");
    looked.outcome->byAgent = nlohmann::json{{"avgen", {{"toolCalls", 3}}}};
    CHECK(isConversation(fromJournal(looked)));

    CHECK_FALSE(isConversation(fromJournal(turn("r/t7", 1, "do it", "failed"))));
    CHECK_FALSE(isConversation(fromJournal(turn("r/t8", 1, "do it", "cancelled"))));
    app::JournalIteration undone = turn("r/t9", 1, "do it");
    undone.outcome->rolledBack = true;
    CHECK_FALSE(isConversation(fromJournal(undone)));
    Iteration noOutcome;
    noOutcome.id = "r/t10";
    CHECK_FALSE(isConversation(noOutcome)); // the run ended before it finished: shown as an iteration, as before
}

TEST_CASE("The thread shows a question and its answer as chat; the header says Ready", "[ui][create][chat][adr2651]") {
    app::JournalState journal;
    journal.iterations.push_back(turn("r/t1", 1, "Make the fog breathe"));
    journal.iterations.back().outcome->changedTargets = {"scene/volumeDensity"};
    journal.iterations.push_back(turn("r/t2", 2, "howd it go")); // an older journal numbered it; it reads as chat now
    journal.messages = {say("r/t1", "person", "Make the fog breathe"), say("r/t1", "orchestrator", "The fog follows the bass."),
                        say("r/t2", "person", "howd it go"), say("r/t2", "orchestrator", "It went well: the fog breathes.")};
    IterationLog log;
    log.reset(journal, "s-1");
    ThreadInputs in;
    in.log = &log;
    const std::vector<ThreadRow> rows = buildThread(in);
    using K = ThreadRowKind;
    std::vector<K> kinds;
    for (const ThreadRow& r : rows) {
        kinds.push_back(r.kind);
    }
    CHECK(kinds == std::vector<K>{K::Section, K::Person, K::Orchestrator, K::Person, K::Orchestrator});
    CHECK(rows[0].n == 1);
    CHECK(rows[3].text == "howd it go");
    CHECK(rows[3].n == 0);
    CHECK(rows[4].text == "It went well: the fog breathes.");

    // The newest work is iteration 1: notes are made on it, a revision follows it.
    REQUIRE(log.newestWork() != nullptr);
    CHECK(log.newestWork()->id == "r/t1");
    CHECK(log.newest()->id == "r/t2");

    HeaderFacts hf;
    hf.hasPlane = true;
    hf.configured = true;
    hf.projectOpen = true;
    hf.newest = log.newest();
    const HeaderState h = headerFor(hf);
    CHECK(h.chip == "Ready");
    CHECK(h.chip.find("Iteration") == std::string::npos);
}

TEST_CASE("A conversation turn owns no result window; the rail groups renders by the work around it",
          "[ui][create][chat][results][adr2651]") {
    app::JournalState journal;
    journal.iterations.push_back(turn("r/t1", 1, "make the fog thicker"));
    journal.iterations.back().outcome->changedTargets = {"scene/fogDensity"};
    journal.iterations.push_back(turn("r/t2", 2, "howd it go"));
    journal.iterations.back().at = "2026-12-13T10:05:00Z";
    IterationLog log;
    log.reset(journal, "r");
    const std::vector<IterationWindow> windows = iterationWindows(log);
    REQUIRE(windows.size() == 1);
    CHECK(windows[0].id == "r/t1");
}
