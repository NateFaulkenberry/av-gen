// Claude accounts (ADR-2298; programme 114 C0.1). The model against the fake `claude` in tests/support/fake-claude:
// every launch carries an explicit per-account CLAUDE_CONFIG_DIR and none of the credential variables; the settings
// never hold anything token-shaped; Remove signs out first and deletes only that account's folder; labels round-trip;
// a missing binary is the "not installed" state.

#include <functional>
#include "ai/claude_env.hpp"
#include "app/claude_accounts.hpp"
#include "app/settings.hpp"
#include "ui/shell/account_menu_logic.hpp"

#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace avgen;
using namespace avgen::app::claude;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

const fs::path kFakeDir = fs::path(AVGEN_SOURCE_DIR) / "tests" / "support" / "fake-claude";

std::string readAll(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

std::vector<std::string> lines(const fs::path& p) {
    std::vector<std::string> out;
    std::ifstream in(p);
    for (std::string l; std::getline(in, l);) out.push_back(l);
    return out;
}

// A scratch preferences folder and a fake environment for one test. The parent environment deliberately carries every
// credential variable and an inherited CLAUDE_CONFIG_DIR, so the scrub is what is being tested.
struct Rig {
    fs::path root;
    fs::path prefs;
    fs::path log;
    app::AppSettings settings;
    std::vector<std::string> env;

    explicit Rig(const std::string& name, std::vector<std::string> extra = {}) {
        root = fs::temp_directory_path() / ("avgen-claude-" + name + "-" + std::to_string(::getpid()));
        fs::remove_all(root);
        prefs = root / "prefs";
        fs::create_directories(prefs);
        log = root / "fake-claude.log";
        env = {"PATH=" + kFakeDir.string() + ":/usr/bin:/bin",
               "HOME=" + (root / "home").string(),
               "ANTHROPIC_API_KEY=sk-ant-api03-PARENTKEYPARENTKEYPARENTKEYPARENTKEY",
               "ANTHROPIC_AUTH_TOKEN=parent-auth-token",
               "CLAUDE_CODE_OAUTH_TOKEN=sk-ant-oat01-PARENTOAUTHPARENTOAUTHPARENTOAUTH",
               "CLAUDE_CONFIG_DIR=" + (root / "home" / ".claude").string(),
               "CLAUDECODE=1",
               "FAKE_CLAUDE_LOG=" + log.string()};
        env.insert(env.end(), extra.begin(), extra.end());
    }
    ~Rig() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    void save() const { REQUIRE(settings.save(app::AppSettings::pathIn(prefs))); }
};

} // namespace

TEST_CASE("Claude accounts: every launch sets an explicit per-account CLAUDE_CONFIG_DIR and scrubs credentials",
          "[app][claude][accounts]") {
    Rig rig("launch", {"FAKE_CLAUDE_LOGIN=ok"});
    ClaudeAccounts accounts(rig.prefs, rig.settings.claude, rig.env, rig.root / "home");
    accounts.refresh();
    REQUIRE(accounts.binary().installed());
    CHECK(accounts.binary().location.path == kFakeDir / "claude");

    const auto a = accounts.add("Personal");
    const auto b = accounts.add("Studio");
    REQUIRE(a);
    REQUIRE(b);
    REQUIRE(accounts.signIn(*a));
    REQUIRE(accounts.signIn(*b));
    REQUIRE(accounts.waitIdle(10s));
    CHECK(accounts.binary().version == "2.1.330");
    CHECK(accounts.status(*a).state == AccountState::SignedIn);
    CHECK(accounts.status(*a).email == "person@example.com");
    CHECK(accounts.status(*a).organisation == "Example Org");
    REQUIRE(accounts.signOut(*b));
    REQUIRE(accounts.waitIdle(10s));
    CHECK(accounts.status(*b).state == AccountState::SignedOut);
    CHECK(accounts.status(*a).state == AccountState::SignedIn); // each folder keeps its own sign-in

    const auto log = lines(rig.log);
    REQUIRE(log.size() == 6); // --version, 2 x login, the 2 checks that follow them, 1 x logout
    const std::string dirA = accountDir(rig.prefs, *a).string();
    const std::string dirB = accountDir(rig.prefs, *b).string();
    int logins = 0;
    for (const std::string& l : log) {
        INFO(l);
        CHECK(l.find("config=<unset>") == std::string::npos);
        CHECK(l.find("/home/.claude") == std::string::npos); // the inherited default folder is never passed on
        CHECK(l.find("apikey=unset") != std::string::npos);
        CHECK(l.find("oauth=unset") != std::string::npos);
        if (l.starts_with("argv=auth ")) {
            CHECK((l.find("config=" + dirA + " ") != std::string::npos ||
                   l.find("config=" + dirB + " ") != std::string::npos));
        }
        if (l.starts_with("argv=--version")) {
            CHECK(l.find("config=" + noAccountDir(rig.prefs).string() + " ") != std::string::npos);
        }
        logins += l.starts_with("argv=auth login") ? 1 : 0;
    }
    CHECK(logins == 2);
    // The default folder the parent named was never created or written.
    CHECK_FALSE(fs::exists(rig.root / "home" / ".claude"));
}

TEST_CASE("Claude accounts: makeLaunch takes its environment from ai::claude_env", "[app][claude][accounts]") {
    const std::vector<std::string> parent = {"PATH=/usr/bin", "CLAUDE_CONFIG_DIR=/elsewhere", "ANTHROPIC_API_KEY=x"};
    CHECK_FALSE(makeLaunch("/bin/echo", {}, {"auth", "status"}, parent));
    CHECK_FALSE(makeLaunch({}, "/tmp/acc", {"auth", "status"}, parent));
    const auto l = makeLaunch("/bin/echo", "/tmp/acc-1", {"auth", "status"}, parent);
    REQUIRE(l);
    CHECK(l->argv == std::vector<std::string>{"/bin/echo", "auth", "status"});
    const auto env = ai::claude_env::accountEnvironment("/tmp/acc-1", parent);
    REQUIRE(env);
    CHECK(l->env == *env);
}

TEST_CASE("Claude accounts: the preferences never hold anything token-like", "[app][claude][accounts]") {
    Rig rig("tokens", {"FAKE_CLAUDE_LOGIN=ok"});
    ClaudeAccounts accounts(rig.prefs, rig.settings.claude, rig.env, rig.root / "home");
    accounts.refresh();
    const auto a = accounts.add("Personal");
    REQUIRE(a);
    REQUIRE(accounts.signIn(*a)); // the fake prints a token-shaped line during its login
    REQUIRE(accounts.waitIdle(10s));
    REQUIRE(accounts.status(*a).state == AccountState::SignedIn);
    CHECK(accounts.poll());
    rig.save();

    const std::string text = readAll(app::AppSettings::pathIn(rig.prefs));
    CHECK(text.find("sk-ant") == std::string::npos);
    CHECK(text.find("person@example.com") == std::string::npos); // read live, never stored
    const auto doc = nlohmann::json::parse(text);
    REQUIRE(doc.contains("claude"));
    std::vector<std::string> keys;
    for (const auto& [k, v] : doc.at("claude").items()) keys.push_back(k);
    // An exact allowlist, not "any key": C0.1's three, the three U-20 adds (ADR-2322), the art lane's tool paths
    // (ADR-2419: Blender, blender-mcp; ADR-3092: Houdini; ADR-3093: Substance 3D Designer) and the readable folders
    // (ADR-3085: paths only, each checked like every other value). Under "agents", filmed takes (ADR-3296) adds where
    // the reader of takes is installed (a path) and that a person agreed to its licences in Settings (a yes or no).
    CHECK(keys == std::vector<std::string>{"accounts", "activeAccount", "agents", "effort", "executable", "model",
                                           "readableFolders"});
    CHECK(doc.at("claude").at("readableFolders") == nlohmann::json::array({"~/Desktop", "~/Documents/AV Gen"}));
    {
        std::vector<std::string> agentKeys;
        for (const auto& [k, v] : doc.at("claude").at("agents").items()) agentKeys.push_back(k);
        CHECK(agentKeys == std::vector<std::string>{"art", "atOnce", "blender", "blenderMcp", "designer", "engine",
                                                    "filmReader", "filmReaderAgreed", "houdini", "materialLibrary",
                                                    "painter", "painterVramMb", "reviewer"});
        const auto& agents = doc.at("claude").at("agents");
        REQUIRE(agents.at("filmReaderAgreed").is_boolean());
        CHECK_FALSE(agents.at("filmReaderAgreed").get<bool>()); // nobody has agreed
        REQUIRE(agents.at("filmReader").is_string());
        CHECK(agents.at("filmReader").get<std::string>().empty()); // not set up
    }
    {
        CHECK(doc.at("claude").at("model").is_string());
        CHECK(doc.at("claude").at("effort").is_string());
    }
    // No value anywhere in the section looks like a credential, however it is nested.
    std::function<void(const nlohmann::json&)> noCredential = [&](const nlohmann::json& n) {
        if (n.is_object() || n.is_array()) {
            for (const auto& c : n) noCredential(c);
        } else if (n.is_string()) {
            INFO(n.get<std::string>());
            CHECK_FALSE(looksLikeCredential(n.get<std::string>()));
        }
    };
    noCredential(doc.at("claude"));
    for (const auto& row : doc.at("claude").at("accounts")) {
        std::vector<std::string> rowKeys;
        for (const auto& [k, v] : row.items()) rowKeys.push_back(k);
        CHECK(rowKeys == std::vector<std::string>{"id", "label"});
    }
    // Nothing Studio wrote anywhere in its preferences carries the token the child printed.
    for (const auto& e : fs::recursive_directory_iterator(rig.prefs)) {
        if (e.is_regular_file() && e.path().filename() != "fake-auth") {
            INFO(e.path().string());
            CHECK(readAll(e.path()).find("sk-ant") == std::string::npos);
        }
    }

    // And the reader refuses a hand-edited file that carries one, by key or by value.
    nlohmann::json bad = doc;
    bad["claude"]["accounts"][0]["oauthToken"] = "abc";
    CHECK_FALSE(app::AppSettings::fromJson(bad));
    bad = doc;
    bad["claude"]["apiKey"] = "x";
    CHECK_FALSE(app::AppSettings::fromJson(bad));
    bad = doc;
    bad["claude"]["accounts"][0]["label"] = "sk-ant-oat01-ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    CHECK_FALSE(app::AppSettings::fromJson(bad));
    bad = doc;
    bad["claude"]["accounts"][0]["refresh"] = "x";
    CHECK_FALSE(app::AppSettings::fromJson(bad));
    // A label typed into Settings that looks like a key is refused too.
    CHECK_FALSE(accounts.add("sk-ant-api03-ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"));
}

TEST_CASE("Claude accounts: remove signs out first and deletes only that account's folder", "[app][claude][accounts]") {
    Rig rig("remove", {"FAKE_CLAUDE_LOGIN=ok"});
    ClaudeAccounts accounts(rig.prefs, rig.settings.claude, rig.env, rig.root / "home");
    accounts.refresh();
    const auto a = accounts.add("Personal");
    const auto b = accounts.add("Studio");
    REQUIRE(a);
    REQUIRE(b);
    REQUIRE(accounts.signIn(*a));
    REQUIRE(accounts.signIn(*b));
    REQUIRE(accounts.waitIdle(10s));
    // A transcript in the shared store, reached through the account's `projects` link.
    fs::create_directories(transcriptsDir(rig.prefs) / "prj");
    std::ofstream(transcriptsDir(rig.prefs) / "prj" / "s.jsonl") << "{}\n";
    REQUIRE(fs::is_symlink(accountDir(rig.prefs, *a) / "projects"));
    REQUIRE(fs::exists(accountDir(rig.prefs, *a) / "projects" / "prj" / "s.jsonl"));
    REQUIRE(rig.settings.claude.activeAccount == *a);
    std::ofstream(rig.log, std::ios::trunc).close();

    REQUIRE(accounts.remove(*a));
    REQUIRE(accounts.waitIdle(10s));
    const auto log = lines(rig.log);
    REQUIRE_FALSE(log.empty());
    CHECK(log.front().starts_with("argv=auth logout | config=" + accountDir(rig.prefs, *a).string() + " "));
    CHECK_FALSE(fs::exists(accountDir(rig.prefs, *a)));
    CHECK(fs::exists(accountDir(rig.prefs, *b) / "fake-auth")); // the other account is untouched
    CHECK(fs::exists(transcriptsDir(rig.prefs) / "prj" / "s.jsonl")); // the shared store is not followed
    CHECK(rig.settings.claude.find(*a) == nullptr);
    CHECK(rig.settings.claude.activeAccount == *b);
    CHECK(accounts.status(*b).state == AccountState::SignedIn);
}

TEST_CASE("Claude accounts: a failed sign-out keeps the account unless removal is forced", "[app][claude][accounts]") {
    Rig rig("logoutfail", {"FAKE_CLAUDE_LOGIN=ok", "FAKE_CLAUDE_LOGOUT=fail"});
    ClaudeAccounts accounts(rig.prefs, rig.settings.claude, rig.env, rig.root / "home");
    accounts.refresh();
    const auto a = accounts.add("Personal");
    REQUIRE(a);
    REQUIRE(accounts.signIn(*a));
    REQUIRE(accounts.waitIdle(10s));
    REQUIRE(accounts.remove(*a));
    REQUIRE(accounts.waitIdle(10s));
    CHECK(fs::exists(accountDir(rig.prefs, *a)));
    CHECK(rig.settings.claude.find(*a) != nullptr);
    CHECK(accounts.status(*a).state == AccountState::Error);
    CHECK(accounts.status(*a).detail.find("not removed") != std::string::npos);
    REQUIRE(accounts.remove(*a, true));
    REQUIRE(accounts.waitIdle(10s));
    CHECK_FALSE(fs::exists(accountDir(rig.prefs, *a)));
    CHECK(rig.settings.claude.accounts.empty());
}

TEST_CASE("Claude accounts: sign-in can be cancelled or fail, and says so", "[app][claude][accounts]") {
    SECTION("cancel") {
        Rig rig("cancel", {"FAKE_CLAUDE_LOGIN=hang"});
        ClaudeAccounts accounts(rig.prefs, rig.settings.claude, rig.env, rig.root / "home");
        accounts.refresh();
        const auto a = accounts.add("Personal");
        REQUIRE(a);
        REQUIRE(accounts.signIn(*a));
        CHECK_FALSE(accounts.waitIdle(300ms)); // the browser flow is waiting
        CHECK(accounts.status(*a).state == AccountState::SigningIn);
        CHECK_FALSE(accounts.signIn(*a)); // one at a time
        accounts.cancelSignIn(*a);
        REQUIRE(accounts.waitIdle(10s));
        CHECK(accounts.status(*a).state == AccountState::SignedOut);
        CHECK(accounts.message().find("cancelled") != std::string::npos);
    }
    SECTION("fail") {
        Rig rig("fail", {"FAKE_CLAUDE_LOGIN=fail"});
        ClaudeAccounts accounts(rig.prefs, rig.settings.claude, rig.env, rig.root / "home");
        accounts.refresh();
        const auto a = accounts.add("Personal");
        REQUIRE(a);
        REQUIRE(accounts.signIn(*a));
        REQUIRE(accounts.waitIdle(10s));
        CHECK(accounts.status(*a).state == AccountState::Error);
        CHECK(accounts.status(*a).detail.find("denied") != std::string::npos);
    }
    SECTION("removing while signing in ends the sign-in") {
        Rig rig("removehang", {"FAKE_CLAUDE_LOGIN=hang"});
        ClaudeAccounts accounts(rig.prefs, rig.settings.claude, rig.env, rig.root / "home");
        accounts.refresh();
        const auto a = accounts.add("Personal");
        REQUIRE(a);
        REQUIRE(accounts.signIn(*a));
        REQUIRE(accounts.remove(*a));
        REQUIRE(accounts.waitIdle(10s));
        CHECK(rig.settings.claude.accounts.empty());
        CHECK_FALSE(fs::exists(accountDir(rig.prefs, *a)));
    }
}

TEST_CASE("Claude accounts: labels round-trip through the settings file", "[app][claude][accounts]") {
    Rig rig("labels");
    {
        ClaudeAccounts accounts(rig.prefs, rig.settings.claude, rig.env, rig.root / "home");
        accounts.refresh();
        const auto a = accounts.add("  Personal  ");
        const auto b = accounts.add("Studio — night shift");
        REQUIRE(a);
        REQUIRE(b);
        CHECK_FALSE(accounts.add("personal")); // a duplicate, ignoring case
        CHECK_FALSE(accounts.add("   "));
        REQUIRE(accounts.rename(*a, "Home"));
        CHECK_FALSE(accounts.rename(*a, "studio — NIGHT shift"));
        REQUIRE(accounts.setActive(*b));
        REQUIRE(accounts.waitIdle(10s));
    }
    rig.save();
    const auto loaded = app::AppSettings::load(app::AppSettings::pathIn(rig.prefs));
    REQUIRE(loaded);
    CHECK(loaded->claude == rig.settings.claude);
    REQUIRE(loaded->claude.accounts.size() == 2);
    CHECK(loaded->claude.accounts[0].label == "Home");
    CHECK(loaded->claude.accounts[1].label == "Studio — night shift");
    CHECK(loaded->claude.activeAccount == loaded->claude.accounts[1].id);

    // An unusable id is dropped (never made into a path); an active id naming no row is cleared.
    nlohmann::json doc = rig.settings.claude.toJson();
    doc["accounts"].push_back({{"id", "../../escape"}, {"label", "Bad"}});
    doc["activeAccount"] = "acc-missing";
    const auto parsed = ClaudeSettings::fromJson(doc);
    REQUIRE(parsed);
    CHECK(parsed->accounts.size() == 2);
    CHECK(parsed->activeAccount.empty());
}

TEST_CASE("Claude accounts: no binary is the not-installed state, and nothing is launched", "[app][claude][accounts]") {
    Rig rig("missing");
    rig.env[0] = "PATH=/usr/bin:/bin:" + (rig.root / "nothing").string(); // no claude here (none in /usr/bin on macOS)
    ClaudeAccounts accounts(rig.prefs, rig.settings.claude, rig.env, rig.root / "home");
    accounts.refresh();
    if (accounts.binary().installed()) {
        SKIP("a `claude` is installed in /usr/bin or /bin on this machine");
    }
    CHECK_FALSE(accounts.binary().location.configured);
    const auto a = accounts.add("Personal");
    REQUIRE(a); // an account can be prepared before Claude Code is installed
    CHECK(accounts.status(*a).state == AccountState::Unknown);
    CHECK_FALSE(accounts.signIn(*a));
    CHECK_FALSE(accounts.signOut(*a));
    CHECK_FALSE(accounts.remove(*a)); // it cannot be signed out first...
    CHECK(accounts.remove(*a, true)); // ...unless the person says remove anyway
    CHECK_FALSE(accounts.busy());
    CHECK_FALSE(fs::exists(rig.log)); // nothing ran

    // A configured path that is not executable is said plainly.
    rig.settings.claude.executable = (rig.root / "not-there" / "claude").string();
    accounts.refresh();
    CHECK_FALSE(accounts.binary().installed());
    CHECK(accounts.binary().location.configured);
    CHECK_FALSE(accounts.binary().location.problem.empty());
    // A configured path that is executable wins over PATH.
    rig.settings.claude.executable = (kFakeDir / "claude").string();
    accounts.refresh();
    CHECK(accounts.binary().installed());
    CHECK(accounts.binary().location.configured);
    // ~/.local/bin is the native installer's place, found when PATH has none.
    const BinaryLocation native = locateClaude("", "/usr/bin", kFakeDir.parent_path().parent_path());
    CHECK(native.path.empty()); // tests/.local/bin does not exist
    CHECK(kInstallDocsUrl == std::string("https://code.claude.com/docs/en/setup"));
}

TEST_CASE("Claude accounts: auth status parsing and the expired state", "[app][claude][accounts]") {
    const auto now = std::chrono::system_clock::from_time_t(1'800'000'000);
    const auto out = parseAuthStatus(R"({"loggedIn": false, "authMethod": "none", "loginExpiresAt": null})", 0, now);
    CHECK(out.state == AccountState::SignedOut);
    const auto in = parseAuthStatus(
        R"({"loggedIn": true, "authMethod": "claude.ai", "email": "a@example.com", "orgName": "Org", "loginExpiresAt": 1800086400000})",
        0, now);
    CHECK(in.state == AccountState::SignedIn);
    CHECK(in.email == "a@example.com");
    CHECK(in.organisation == "Org");
    REQUIRE(in.loginExpiresAt);
    CHECK(expiryText(in).starts_with("Sign in again by "));
    const auto expiredMs = parseAuthStatus(R"({"loggedIn": true, "loginExpiresAt": 1799990000000})", 0, now);
    CHECK(expiredMs.state == AccountState::Expired);
    CHECK(expiryText(expiredMs).starts_with("Expired "));
    const auto expiredSeconds = parseAuthStatus(R"({"loggedIn": false, "loginExpiresAt": 1799990000})", 0, now);
    CHECK(expiredSeconds.state == AccountState::Expired);
    const auto expiredIso = parseAuthStatus(R"({"loggedIn": true, "loginExpiresAt": "2026-01-01T00:00:00Z"})", 0, now);
    CHECK(expiredIso.state == AccountState::Expired);
    const auto warned = parseAuthStatus("warning: something\n{\"loggedIn\": true}\n", 0, now);
    CHECK(warned.state == AccountState::SignedIn);
    const auto broken = parseAuthStatus("boom: no such command", 2, now);
    CHECK(broken.state == AccountState::Error);
    CHECK(broken.detail.find("exit 2") != std::string::npos);
    const auto apiKey = parseAuthStatus(R"({"loggedIn": true, "authMethod": "api_key"})", 0, now);
    CHECK_FALSE(apiKey.detail.empty());

    CHECK(parseVersion("2.1.330 (Claude Code)\n") == "2.1.330");
    CHECK(parseVersion("Claude Code") == "");
    CHECK(compareVersions("2.1.330", kMinimumVersion) > 0);
    CHECK(compareVersions("2.1.99", "2.1.318") < 0);
    CHECK(compareVersions("2.1.318", "2.1.318") == 0);
    CHECK(validAccountId("acc-0f3a9c21"));
    CHECK_FALSE(validAccountId("acc-"));
    CHECK_FALSE(validAccountId("acc-../x"));
    CHECK_FALSE(validAccountId("other"));
    CHECK(looksLikeCredential("sk-ant-oat01-abcdefghijkl"));
    CHECK(looksLikeCredential("eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiIxIn0.abc"));
    CHECK_FALSE(looksLikeCredential("Studio — night shift"));
    CHECK_FALSE(looksLikeCredential("/Users/someone/.local/bin/claude"));
}

TEST_CASE("Claude accounts: an expired login reads as expired through the real launch", "[app][claude][accounts]") {
    Rig rig("expired");
    ClaudeAccounts accounts(rig.prefs, rig.settings.claude, rig.env, rig.root / "home");
    accounts.refresh();
    const auto a = accounts.add("Personal");
    REQUIRE(a);
    std::ofstream(accountDir(rig.prefs, *a) / "fake-auth") << "email=a@example.com\norg=Org\nexpires=1700000000\n";
    accounts.checkStatus(*a);
    CHECK(accounts.status(*a).state == AccountState::Checking);
    REQUIRE(accounts.waitIdle(10s));
    CHECK(accounts.status(*a).state == AccountState::Expired);
    CHECK(fs::status(accountDir(rig.prefs, *a)).permissions() == fs::perms::owner_all); // 0700
}

TEST_CASE("Claude accounts: the project bar's account menu says the active account and its state",
          "[app][claude][accounts][ui]") {
    Rig rig("menu", {"FAKE_CLAUDE_LOGIN=ok"});
    ClaudeAccounts accounts(rig.prefs, rig.settings.claude, rig.env, rig.root / "home");
    accounts.refresh();
    auto m = ui::shell::accountMenuFrom(accounts, false);
    CHECK(m.shown);
    CHECK(m.label == "Claude");
    CHECK(m.state == "No account");
    CHECK(m.footer == std::string("The assistant runs on this account."));
    CHECK_FALSE(ui::shell::accountMenuFrom(accounts, true).shown); // manual-only: no agents, no menu

    const auto a = accounts.add("Personal");
    const auto b = accounts.add("Studio");
    REQUIRE(a);
    REQUIRE(b);
    REQUIRE(accounts.signIn(*a));
    REQUIRE(accounts.waitIdle(10s));
    m = ui::shell::accountMenuFrom(accounts, false);
    CHECK(m.label == "Personal");
    CHECK(m.state == "Signed in");
    CHECK(m.tone == ui::shell::AccountTone::Good);
    REQUIRE(m.rows.size() == 2);
    CHECK(m.rows[0].active);
    CHECK(m.rows[0].detail == "person@example.com");
    CHECK(m.rows[1].state == "Not signed in");
    CHECK(m.note.empty());
    REQUIRE(accounts.setActive(*b));
    m = ui::shell::accountMenuFrom(accounts, false);
    CHECK(m.label == "Studio");
    CHECK(m.tone == ui::shell::AccountTone::Muted);

    rig.settings.claude.executable = (rig.root / "none").string();
    accounts.refresh();
    m = ui::shell::accountMenuFrom(accounts, false);
    CHECK(m.state == "Not installed");
    CHECK(m.note == "Claude Code is not installed.");
}
