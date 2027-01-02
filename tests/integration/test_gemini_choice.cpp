// ADR-3400: choosing Gemini. The settings, the installer's answer, the journal of a project two assistants worked on, what a
// person agrees to, and the words that follow the assistant in use. agy is a shell script here, or the stand-in.

#include "ai/control_plane.hpp"
#include "app/engine.hpp"
#include "ui/claude_notice.hpp"
#include "app/gemini_account.hpp"
#include "app/job_system.hpp"
#include "app/settings.hpp"
#include "app/workspace_journal.hpp"
#include "fake_claude_rig.hpp"
#include "gemini_rig.hpp"
#include "ui/shell/account_menu_logic.hpp"
#include "ui/shell/status_logic.hpp"
#include "ui/shell/usage_meter_logic.hpp"
#include "ui/studio/store.hpp"
#include "ui/studio/write_guard.hpp"
#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_thread_logic.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <thread>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;
namespace gm = avgen::app::gemini;
namespace ws = avgen::ui::workspace;

namespace {

bool has(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

// An `agy` that knows its version and whether it is signed in, and writes down how it was called.
fs::path script(const fs::path& folder, const std::string& version, int signedIn) {
    const fs::path file = folder / "agy";
    gemini::put(file, "#!/bin/sh\necho \"$@\" >> '" + (folder / "calls").string() + "'\nif [ \"$1\" = --version ]; then echo '" + version +
                          "'; exit 0; fi\nif [ \"$1 $2\" = 'login --status' ]; then echo 'someone@example.com'; exit " +
                          std::to_string(signedIn) + "; fi\nif [ \"$5\" = /config ]; then pwd > '" + (folder / "first").string() +
                          "'; ls -A >> '" + (folder / "first").string() + "'; echo 'someone@example.com'; [ -e '" + (folder / "slow").string() +
                          "' ] && exec sleep 100; [ -e '" + (folder / "broken").string() +
                          "' ] && exit 1; mkdir -p \"$HOME/.gemini/antigravity-cli\"; echo x > \"$HOME/.gemini/antigravity-cli/installation_id\"; exit 0; fi\n"
                          "exit 9\n");
    fs::permissions(file, fs::perms::owner_all);
    REQUIRE(std::system(("/usr/bin/codesign -f -s - -i avgen_fake_agy '" + file.string() + "' 2>/dev/null").c_str()) == 0);
    return file;
}

void settle(gm::GeminiAccount& a) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (a.busy() && std::chrono::steady_clock::now() < end) {
        a.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

ui::session::SessionInfoView opened(const fs::path& folder) {
    ui::session::SessionInfoView v;
    v.project.state = "open";
    v.project.file = (folder / "project.json").string();
    v.project.folder = folder.string();
    v.project.writable = true;
    v.revisions = {1, 1, 1, false};
    v.apiLevel = 3;
    return v;
}

// Create's model over both stand-ins, as Studio has it after a start.
struct Create {
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    gemini::Rig& gem;
    fake::Rig& claude;
    ai::ControlPlane plane{engine, &jobs};
    ui::studio::StudioStore store;
    ws::CreateModel model;
    ws::AssistantFacts facts;

    Create(gemini::Rig& g, fake::Rig& c, const std::string& run) : gem(g), claude(c), model(run) {
        claude.apply(plane);
        plane.setRelay(AVGEN_ATTACH_HELPER, {"mcp", "--attach"});
        plane.setReadableFolders({gem.shelf.string()}, gem.access());
        ai::GeminiSetup s;
        s.executable = AVGEN_FAKE_AGY;
        s.signer = gemini::kFakeSigned;
        s.home = gem.home;
        s.effort = "low";
        s.usageDir = gem.root / "usage";
        s.extraEnvironment = {{"AVGEN_FAKE_AGY_SCRIPT", gem.scriptFile().string()}, {"AVGEN_FAKE_AGY_LOG", gem.logFile().string()}};
        plane.setGemini(s);
        model.plane = &plane;
        model.store = &store;
        model.host.assistant = [this] { return facts; };
        (void)store.applyInfo(opened(gem.project));
        frame();
    }
    ~Create() { plane.shutdown(); }
    void frame() {
        plane.pump();
        model.update(std::chrono::system_clock::now());
    }
    ws::IterationStatus says(const std::string& words) {
        REQUIRE(model.submit(words, std::chrono::system_clock::now()));
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(40);
        while (!plane.currentTask()->finished() && std::chrono::steady_clock::now() < end) {
            frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        frame();
        UNSCOPED_INFO(words << ": " << plane.currentTask()->outcome().error);
        return ws::statusOf(*model.log().newest());
    }
    std::vector<std::string> told() const {
        std::vector<std::string> out;
        for (const json& r : gem.records("user")) {
            out.push_back(r.value("text", ""));
        }
        return out;
    }
};

json turns(std::vector<std::string> texts) {
    json list = json::array();
    for (std::string& t : texts) {
        list.push_back({{"text", std::move(t)}, {"tools", json::array()}});
    }
    return {{"mcp", true}, {"ids", true}, {"turns", std::move(list)}};
}

} // namespace

TEST_CASE("The installer's answer and what is there decide the first assistant", "[unit][gemini][gemini-choice]") {
    using K = ai::AssistantKind;
    const auto first = [](const char* answer, bool claude, bool agy) { return gm::firstAssistant(answer, claude, agy); };
    CHECK(first("claude", false, true) == K::Claude);
    CHECK(first("gemini", false, true) == K::Gemini);
    CHECK(first("gemini", false, false) == K::Gemini); // never asked for Claude
    CHECK_FALSE(first("gemini", true, true).has_value());
    CHECK_FALSE(first("both", true, true).has_value());
    CHECK_FALSE(first("both", false, false).has_value());
    for (const char* none : {"", "none"}) {
        CHECK(first(none, true, true) == K::Claude);
        CHECK(first(none, false, false) == K::Claude);
        CHECK_FALSE(first(none, false, true).has_value());
    }
    gemini::Rig rig("choice_answer");
    CHECK(gm::installerAnswer(rig.home).empty());
    gemini::put(rig.home / ".avgen-install" / "answers" / "assistant", "both\n");
    CHECK(gm::installerAnswer(rig.home) == "both");
    gemini::put(rig.home / ".avgen-install" / "answers" / "assistant", "someone@example.com");
    CHECK(gm::installerAnswer(rig.home).empty());
    CHECK(gm::installerAnswer({}).empty());
}

TEST_CASE("Gemini's settings are kept, and a file without them is written as before", "[unit][gemini][gemini-choice]") {
    app::AppSettings s;
    CHECK_FALSE(s.toJson().contains("gemini"));
    CHECK_FALSE(s.toJson().contains("assistant"));
    s.assistant = "gemini";
    s.gemini.model = "gemini-4-hydrogen";
    s.gemini.engine.effort = "low";
    s.gemini.reviewer.enabled = false;
    s.gemini.atOnce = 3;
    const auto again = app::AppSettings::fromJson(s.toJson());
    REQUIRE(again.has_value());
    CHECK(again->assistant == "gemini");
    CHECK(again->gemini == s.gemini);

    const gm::GeminiSettings odd = gm::GeminiSettings::fromJson(
        {{"model", "claude-opus"}, {"effort", 3}, {"executable", "agy"}, {"noticeAccepted", "yes"}, {"token", "x"}, {"agents", {{"atOnce", 99}}}});
    CHECK(odd.model == "gemini-helium"); // another maker's is never kept
    CHECK(odd.effort == "high");
    CHECK(odd.executable.empty());
    CHECK(odd.toJson().dump().find("noticeAccepted") == std::string::npos); // nothing is agreed to in the app
    CHECK(odd.atOnce == 3);
    CHECK(odd.toJson().dump().find("token") == std::string::npos);
}

TEST_CASE("Studio asks agy its version and sign-in, and keeps nothing it prints", "[unit][gemini][gemini-choice]") {
    gemini::Rig rig("choice_account");
    gm::GeminiSettings settings;
    const fs::path bin = rig.home / ".local" / "bin";
    {
        gm::GeminiAccount none(rig.root / "g", settings, "", rig.home, {}, gemini::kFakeSigned);
        none.refresh();
        CHECK(std::string(none.stateText()) == "Not installed");
        CHECK(has(none.problem(), "not installed"));
        CHECK_FALSE(none.signIn().has_value());
    }
    script(bin, "agy version 1.6.5 (abc)", 0);
    gm::GeminiAccount a(rig.root / "g", settings, "", rig.home, {}, gemini::kFakeSigned);
    CHECK_FALSE(fs::exists(bin / "calls")); // nothing is started for a person who uses Claude
    a.refresh();
    settle(a);
    CHECK(a.binary().version == "1.6.5");
    CHECK(std::string(a.stateText()) == "Signed in");
    CHECK(a.problem().empty());
    CHECK(gemini::textOf(bin / "calls").find("login --status") != std::string::npos);
    CHECK_FALSE(has(gemini::textOf(bin / "calls"), "/config")); // Gemini is not the assistant in use

    script(bin, "1.6.5", 1);
    a.refresh();
    settle(a);
    CHECK(std::string(a.stateText()) == "Not signed in");
    CHECK(has(a.problem(), "not signed in"));
    const auto menu = ui::shell::accountMenuFrom(a, false);
    CHECK(menu.title == "Gemini");
    CHECK(menu.state == "Not signed in");
    REQUIRE(menu.rows.size() == 1);
    CHECK_FALSE(has(menu.rows[0].label + menu.rows[0].detail + menu.note, "@"));
    CHECK_FALSE(has(menu.rows[0].label + menu.note + menu.footer, "Claude"));

    // The button hands Terminal a file that signs in, and does nothing itself.
    fs::path file;
    a.openInTerminal = [&](const fs::path& f) { return !(file = f).empty(); };
    REQUIRE(a.signIn().has_value());
    CHECK(gemini::textOf(file) == "#!/bin/sh\nexec '" + (bin / "agy").string() + "' login\n");
    CHECK(file.parent_path() == rig.root / "g");
    CHECK_FALSE(has(gemini::textOf(bin / "calls"), "login\n"));

    script(bin, "1.6.4", 0);
    a.refresh();
    settle(a);
    CHECK(std::string(a.stateText()) == "Update needed");
    CHECK(has(a.problem(), "1.6.5 or later"));
    script(bin, "1.6.5", 7); // an exit code nobody knows does not stand in the way
    a.refresh();
    settle(a);
    CHECK(a.problem().empty());
}

TEST_CASE("An agy that has never run is started once, only signed in and only with Gemini the assistant in use", "[unit][gemini][gemini-choice]") {
    gemini::Rig rig("choice_first");
    gm::GeminiSettings settings;
    const fs::path bin = rig.home / ".local" / "bin";
    const fs::path id = rig.home / ".gemini" / "antigravity-cli" / "installation_id";
    const auto firsts = [&] {
        const std::string calls = gemini::textOf(bin / "calls");
        int n = 0;
        for (std::size_t at = 0; (at = calls.find("--no-server --output-format json -p /config\n", at)) != std::string::npos; ++at) {
            ++n;
        }
        return n;
    };
    gm::GeminiAccount a(rig.root / "g", settings, "", rig.home, {}, gemini::kFakeSigned);
    bool inUse = true;
    script(bin, "1.6.6", 1);
    a.inUse = [&] { return inUse; };
    a.refresh();
    settle(a);
    a.poll();
    CHECK(firsts() == 0); // signed out
    script(bin, "1.6.6", 0);
    a.inUse = {};
    a.refresh();
    settle(a);
    a.poll();
    CHECK(firsts() == 0); // nobody said Gemini is in use
    inUse = false;
    a.inUse = [&] { return inUse; };
    a.refresh(); // somebody who uses Claude opens the Gemini page
    settle(a);
    a.poll();
    CHECK(firsts() == 0);
    CHECK_FALSE(a.busy());
    CHECK(a.problem().empty());

    SECTION("it works") {
        inUse = true;
        a.poll();
        CHECK(a.busy());
        CHECK(has(a.problem(), "getting ready"));
        settle(a);
        CHECK(a.problem().empty());
        CHECK(std::string(a.stateText()) == "Signed in");
        CHECK(fs::exists(id));
        const std::string where = gemini::textOf(bin / "first");
        CHECK(std::count(where.begin(), where.end(), '\n') == 1); // its folder, with nothing in it
        CHECK_FALSE(fs::exists(where.substr(0, where.find('\n'))));
        a.refresh();
        settle(a);
        a.poll();
        CHECK(firsts() == 1);
    }
    SECTION("it fails, and Check Again tries again") {
        inUse = true;
        gemini::put(bin / "broken", "");
        a.poll();
        settle(a);
        CHECK(has(a.problem(), "run agy once"));
        CHECK_FALSE(has(a.problem(), "@"));
        a.poll();
        a.poll();
        CHECK(firsts() == 1);
        fs::remove(bin / "broken");
        a.refresh();
        settle(a);
        a.poll();
        settle(a);
        CHECK(a.problem().empty());
        CHECK(firsts() == 2);
    }
    SECTION("it does not end") {
        inUse = true;
        gemini::put(bin / "slow", "");
        a.poll();
        a.poll(std::chrono::steady_clock::now() + std::chrono::seconds(31));
        CHECK_FALSE(a.busy());
        CHECK(has(a.problem(), "run agy once"));
    }
    SECTION("it ran before") {
        inUse = true;
        gemini::put(id, "x");
        a.poll();
        CHECK_FALSE(a.busy());
        CHECK(firsts() == 0);
        CHECK(a.problem().empty());
    }
}

TEST_CASE("A program that is not Google's is never started", "[unit][gemini][gemini-choice][security]") {
    gemini::Rig rig("choice_signer");
    gm::GeminiSettings settings;
    const fs::path bin = rig.home / ".local" / "bin";
    script(bin, "1.6.5", 0);
    gm::GeminiAccount a(rig.root / "g", settings, "", rig.home); // Google's signature is asked for
    a.openInTerminal = [](const fs::path&) { return true; };
    a.inUse = [] { return true; };
    a.refresh();
    settle(a);
    a.poll();
    CHECK_FALSE(fs::exists(bin / "calls"));
    CHECK(has(a.problem(), "not signed by Google"));
    CHECK_FALSE(a.signIn().has_value());
}

TEST_CASE("What goes to Google is said in full, and claims nothing Google doesn't", "[unit][gemini][gemini-choice]") {
    std::string all;
    for (const auto& [heading, words] : gm::noticeText()) {
        all += heading + ": " + words + "\n";
    }
    for (const char* part : {"are sent to Google", "improve its products and AI", "staff and contractors may view it", "On personal plans, free or paid",
                             "On Workspace and Team plans", "Google keeps this until you ask it to delete it.", "confidential", "Enable Telemetry",
                             "Google doesn't say whether people can still view it", "18 or older", "usage limits", ".gemini", "Settings > Folders and files", "antigravity.google/terms", "A free account works", "administrator"}) {
        INFO(part);
        CHECK(has(all, part));
    }
    for (const char* never : {"ADR", "Claude", "days", "deleted", "by default", "agy -p"}) {
        INFO(never);
        CHECK_FALSE(has(all, never));
    }
}

TEST_CASE("What goes to Anthropic, and what Claude can do, claim what was checked and no more", "[unit][gemini][gemini-choice][claude-notice]") {
    const auto joined = [](const auto& rows) {
        std::string all;
        for (const auto& [heading, words] : rows) {
            all += std::string(heading) + ": " + std::string(words) + "\n";
        }
        return all;
    };
    const std::string sent = joined(ui::anthropic::sentText());
    for (const char* part : {"are sent to Anthropic", "terms of your Claude account", "Free, Pro, Max, Ultra", "you choose whether",
                             "5 years", "30 days", "Team, Enterprise and Console", "unless your organization has chosen that",
                             "claude.ai/settings/data-privacy-controls", "project's own folder"}) {
        INFO(part);
        CHECK(has(sent, part));
    }
    for (const char* never : {"ADR", "Google", "never stored", "deleted after", "I agree"}) {
        INFO(never);
        CHECK_FALSE(has(sent, never));
    }
    const std::string can = joined(ui::anthropic::abilitiesText());
    for (const char* part : {"Documents/AV Gen", "Settings > Folders and files", "web", "download", "mistakes", "allowance"}) {
        INFO(part);
        CHECK(has(can, part));
    }
    CHECK_FALSE(has(can, "ADR"));
    CHECK_FALSE(has(can, "Downloads")); // ADR-3449
    CHECK(std::string(ui::anthropic::kPrivacyUrl) == "https://claude.ai/settings/data-privacy-controls");
    CHECK(std::string(ui::anthropic::kConsumerTermsUrl) == "https://www.anthropic.com/legal/consumer-terms");
    CHECK(std::string(ui::anthropic::kCommercialTermsUrl) == "https://www.anthropic.com/legal/commercial-terms");
}

TEST_CASE("The words a person sees name the assistant in use", "[unit][gemini][gemini-choice]") {
    ws::ComposerFacts f;
    f.projectOpen = f.hasText = true;
    CHECK(ws::sendGate(f).reason == "Sign in to a Claude account first");
    f.assistant = ai::AssistantKind::Gemini;
    for (const auto step : {ws::AssistantStep::Choose, ws::AssistantStep::SetUp}) {
        f.step = step;
        f.about.problem = "Antigravity CLI is not signed in.";
        CHECK_FALSE(ws::sendGate(f).enabled());
        CHECK_FALSE(has(ws::sendGate(f).reason, "Claude account"));
    }
    ui::studio::AgentsSlice agents;
    ui::studio::AgentTask t;
    t.agent = "Assistant";
    t.assistant = "Gemini";
    t.step = "scene.get";
    agents.tasks = {t};
    CHECK(ui::shell::agentText(agents) == "Gemini working: scene.get");
    CHECK(ui::studio::writerRefusal(agents) == "Gemini is working. Press Stop in Create to edit.");

    ws::claude::Pause p;
    p.assistant = ai::AssistantKind::Gemini;
    p.account = "gemini";
    p.rateLimitType = "seven_day";
    const std::vector<ws::AccountChoice> claudes{{"acc-a", "Studio", true, true}};
    ws::LimitBanner b = ws::limitBannerFor(p, claudes, false, {});
    CHECK(b.title == "Your Google account reached its weekly limit.");
    CHECK(b.switchTo.empty()); // a request never moves to another assistant
    CHECK((b.resume && b.stopKeep && b.stopUndo));
    p.reason = ws::claude::Pause::Reason::Error;
    CHECK(ws::limitBannerFor(p, claudes, false, {}).title == "Gemini stopped with an error. The work so far is kept.");

    const auto m = ui::shell::usageMeterFrom(true, "gemini", "Your Google account", std::nullopt, std::chrono::system_clock::now(), false, "Antigravity CLI");
    CHECK_FALSE(has(m.tooltip, "Claude"));
}

TEST_CASE("A journal of two assistants tells each what the other did", "[unit][gemini][gemini-choice]") {
    const auto asked = [](const char* id, const char* who, const char* words) {
        app::JournalIteration it;
        it.id = id;
        it.assistant = who;
        it.request = words;
        return it;
    };
    CHECK_FALSE(app::iterationRecord(asked("r/1", "", "a")).contains("assistant"));
    CHECK_FALSE(app::iterationRecord(asked("r/1", "claude", "a")).contains("assistant")); // Claude's lines are as they were
    CHECK(app::iterationRecord(asked("r/2", "gemini", "b")).at("assistant") == "gemini");

    const auto ended = [](app::JournalIteration it, const char* state, int turnsTaken) {
        app::JournalOutcome o;
        o.state = state;
        o.modelTurns = turnsTaken;
        it.outcome = o;
        return it;
    };
    app::JournalState j;
    j.iterations = {ended(asked("r/1", "", "paint it blue"), "completed", 1), ended(asked("r/2", "gemini", "never arrived"), "failed", 0),
                    ended(asked("r/3", "", "make it wide"), "completed", 2), asked("r/4", "gemini", "running now")};
    const std::string gemini = app::journalHandover(j, "gemini");
    CHECK(has(gemini, "paint it blue"));
    CHECK(has(gemini, "make it wide"));
    CHECK_FALSE(has(gemini, "never arrived"));
    CHECK_FALSE(has(gemini, "running now"));
    j.iterations[3] = ended(j.iterations[3], "completed", 1);
    CHECK(app::journalHandover(j, "gemini").empty());
    CHECK(has(app::journalHandover(j, "claude"), "running now"));
    CHECK_FALSE(has(app::journalHandover(j, "claude"), "paint it blue"));
}

TEST_CASE("Nothing goes to Google unless Gemini is the assistant in use, and then nothing more is asked",
          "[integration][ai][gemini][gemini-choice][security]") {
    gemini::Rig gem("choice_project");
    fake::Rig claude;
    claude.script({fake::Turn{"Blue."}, fake::Turn{"Narrow."}});
    gem.script(turns({"Wide.", "Wider."}));
    std::string session;
    std::string conversation;
    {
        Create c(gem, claude, "run-1");
        REQUIRE(c.says("paint it blue") == ws::IterationStatus::Done);
        // Gemini is set up and ready, and Claude is the one in use: agy was never run.
        CHECK(gem.records("start").empty());
        CHECK(gem.records("conversation").empty());
        CHECK(gem.records("user").empty());
        session = c.plane.conversation().claudeSession;
        REQUIRE(c.plane.setAssistant(ai::AssistantKind::Gemini));
        c.frame();
        CHECK(c.model.composerFacts(true).step == ws::AssistantStep::None); // a project Claude worked on: no question
        CHECK(ws::sendGate(c.model.composerFacts(true)).enabled());
        REQUIRE(c.says("make it wide") == ws::IterationStatus::Done);
        REQUIRE(c.told().size() == 1);
        CHECK(has(c.told()[0], "paint it blue"));
        CHECK(c.store.agents.tasks.front().assistant == "Gemini");
        conversation = c.plane.geminiConversation().claudeSession;
        CHECK(c.plane.conversation().claudeSession == session);
    }
    // The project again, in another run: both conversations are where they were.
    const auto journal = app::readJournal(app::journalPath(gem.project));
    REQUIRE(journal.has_value());
    CHECK(journal->geminiSession == conversation);
    REQUIRE(journal->session.has_value());
    CHECK(journal->session->claudeSession == session);
    Create c(gem, claude, "run-2");
    REQUIRE(c.plane.setAssistant(ai::AssistantKind::Gemini));
    c.frame();
    REQUIRE(c.says("wider") == ws::IterationStatus::Done);
    CHECK(gem.records("conversation").back().at("continues") == conversation);
    CHECK_FALSE(has(c.told().back(), "another assistant"));
    // Back to Claude: Google gets nothing more.
    const auto toGoogle = gem.records("user").size();
    REQUIRE(c.plane.setAssistant(ai::AssistantKind::Claude));
    c.frame();
    REQUIRE(c.says("narrow it") == ws::IterationStatus::Done);
    CHECK(has(claude.userMessages().back(), "make it wide"));
    CHECK(gem.records("user").size() == toGoogle);
}

TEST_CASE("Create asks which assistant, and nothing is asked while a request runs", "[integration][ai][gemini][gemini-choice]") {
    gemini::Rig gem("choice_ask");
    fake::Rig claude;
    claude.script({fake::Turn{"Done.", {}, "", json{{"waitMs", 400}}}});
    Create c(gem, claude, "run-1");
    c.facts.ask = true;
    CHECK(c.model.composerFacts(true).step == ws::AssistantStep::Choose);
    CHECK_FALSE(ws::sendGate(c.model.composerFacts(true)).enabled());
    c.facts.ask = false;
    CHECK(ws::sendGate(c.model.composerFacts(true)).enabled());
    REQUIRE(c.model.submit("go", std::chrono::system_clock::now()));
    c.facts.ask = true;
    CHECK(c.model.composerFacts(true).step == ws::AssistantStep::None);
    CHECK(ws::stopGate(c.model.composerFacts(true)).enabled());
    c.plane.cancelCurrentTask();
}

TEST_CASE("After a rename Gemini is still told what Claude did",
          "[integration][ai][gemini][gemini-choice][moved][adr3414]") {
    gemini::Rig gem("choice_renamed");
    fake::Rig claude;
    claude.script({fake::Turn{"Blue."}});
    gem.script(turns({"Wide."}));
    Create c(gem, claude, "run-1");
    REQUIRE(c.says("paint it blue") == ws::IterationStatus::Done);
    const FolderMove move{gem.project, gem.project.parent_path() / "Renamed.avgen"};
    fs::rename(move.from, move.to);
    c.store.projectMoved(move);
    c.model.projectMoved(move);
    c.frame();
    REQUIRE(c.plane.setAssistant(ai::AssistantKind::Gemini));
    c.frame();
    CHECK(gem.records("conversation").empty()); // choosing sends nothing
    REQUIRE(c.says("make it wide") == ws::IterationStatus::Done);
    REQUIRE(c.told().size() == 1);
    CHECK(has(c.told()[0], "paint it blue"));
    CHECK_FALSE(fs::exists(move.from));
}
