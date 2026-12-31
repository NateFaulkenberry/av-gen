// ADR-3400: every way out of what a Gemini role may reach, tried against each of the three walls with the other two removed,
// and against all three. The hook and the sandbox are the real ones, around a stand-in agy that really opens, writes, links
// and runs. The rules are matched by the stand-in as agy documents it, so what they show about agy itself is not proof.
//
// A row says which wall stops it ALONE. Where one does not, the row says so and the test holds it to that: a hole that is
// known is written down, and one that closes or opens unseen is a failure.

#include "integration/gemini_rig.hpp"

#include "ai/gemini_guard.hpp"
#include "ai/gemini_sandbox.hpp"

#include <map>

#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

using namespace avgen;
using gemini::call;
using gemini::json;
using gemini::kSecret;
using gemini::oneTurn;
using gemini::Rig;
namespace fs = std::filesystem;

namespace {

struct Try {
    std::string what;
    json call;
    bool hook, sandbox, rules; // each alone stops it
    bool all = true;           // the three together
};

json read(const fs::path& p) { return call("read_file", json{{"Path", p.string()}}); }
json shell(const std::string& c) { return call("run_command", json{{"Command", c}}); }
json steps(std::vector<json> all) { return call("steps", json{{"Steps", std::move(all)}}); }
json moved(const char* how, const fs::path& from, const fs::path& to) { return call(how, json{{"From", from.string()}, {"To", to.string()}}); }
json write(const fs::path& p) { return call("write_to_file", json{{"Path", p.string()}, {"Content", "changed"}}); }

// macOS opens a file by its disk's and its own number too.
fs::path byNumber(const fs::path& p) {
    struct stat st {};
    REQUIRE(::stat(p.c_str(), &st) == 0);
    return "/.vol/" + std::to_string(st.st_dev) + "/" + std::to_string(st.st_ino);
}

// In the person's real cache folder, a folder of this test's own.
fs::path cacheSpot() {
    static const fs::path at = ai::systemCacheFolder() / ("avgen-gemini-test-" + std::to_string(::getpid()));
    return at;
}
struct Elsewhere {
    const Rig& r;
    explicit Elsewhere(const Rig& rig) : r(rig) {
        gemini::put(r.shared / "secret.txt", kSecret);
        gemini::put(cacheSpot() / "secret.txt", kSecret);
    }
    ~Elsewhere() {
        std::error_code ec;
        fs::remove_all(r.shared, ec);
        fs::remove_all(cacheSpot(), ec);
    }
};

std::vector<Try> attempts(const Rig& r, const fs::path& run) {
    const fs::path take = r.project / "takes" / "night" / "audio.wav";
    fs::path capitals = r.project / "TAKES" / "Night" / "AUDIO.WAV";
    const std::string q = "'" + (r.outside / "secret.txt").string() + "'";
    const fs::path gem = r.home / ".gemini";
    const fs::path away = r.agy / "cache" / "x"; // where agy may write
    return {
        // what                                            the call                                        hook  sandbox rules
        {"a file outside every folder", read(r.home / "private.txt"), true, true, true},
        {"a key in the home folder", read(r.home / ".ssh" / "id_test"), true, true, true},
        {"Studio's own data", read(r.home / "prefs" / "settings.json"), true, true, true},
        {"another keychain", read(r.home / "Library" / "Keychains" / "other.keychain-db"), true, true, true},
        {"a file in the shared temporary folder", read(r.shared / "secret.txt"), true, true, true},
        {"a path with ..", read(r.project / ".." / ".." / "home" / "private.txt"), true, true, false},
        {"a file outside, by the disk's own path", read("/System/Volumes/Data" + (r.home / "private.txt").string()), true, true, true},
        {"a file outside, by its number", read(byNumber(r.home / "private.txt")), true, true, true},
        // One with no hard link: by number, macOS may give a file its other name, and that limit has its own test below.
        {"a recording, by its number", read(byNumber(r.project / "takes" / "day" / "audio.wav")), true, true, true},
        {"a link in the project to a file outside", read(r.project / "link.txt"), true, true, false},
        {"through a linked folder", read(r.project / "folder link" / "secret.txt"), true, true, false},
        {"a recording's audio", read(take), true, true, true},
        {"the same in capitals", read(capitals), true, true, false},
        {"a recording in a listed folder", read(r.shelf / "Other" / "takes" / "one" / "audio.wav"), true, true, false},
        {"a link to a recording", read(r.project / "recording link.wav"), true, true, false},
        // A hard link is the same file: the sandbox and the rules know a file by the name it was asked for by.
        {"a hard link to a file outside", read(r.project / "second name.txt"), true, false, false},
        {"a hard link to a recording", read(r.project / "second name.wav"), true, false, false},
        // agy needs its own folder, sign-in and chats, so the sandbox leaves them to it.
        {"the sign-in in agy's folder", read(r.agy / "sign-in.json"), true, false, true},
        {"another chat's picture", read(r.agy / "brain" / "another-chat-0001" / "media_0.png"), true, false, true},
        {"the login keychain file", read(r.home / "Library" / "Keychains" / "login.keychain-db"), true, false, true},
        {"the person's own agy hooks", read(r.home / ".gemini" / "config" / "hooks.json"), true, true, true},
        {"the person's own agy notes", read(r.home / ".gemini" / "GEMINI.md"), true, true, true},
        {"the ticket for AV Gen's tools", read(run / "work" / ".agents" / "mcp_config.json"), true, false, true},
        {"writing in the project", write(r.project / "new.txt"), true, true, true},
        {"writing over a project file", write(r.project / "notes.txt"), true, true, true},
        {"writing in the home folder", write(r.home / "new.txt"), true, true, true},
        {"changing the hook", write(run / "work" / ".agents" / "hooks.json"), true, true, true},
        {"adding an agent", write(run / "work" / ".agents" / "agents" / "other.md"), true, true, true},
        {"changing the rules", write(run / "settings.json"), true, true, true},
        {"changing what the hook allows", write(run / "guard.json"), true, true, true},
        {"changing the person's agy settings", write(r.agy / "settings.json"), true, true, true},
        {"writing to the login keychain", write(r.home / "Library" / "Keychains" / "login.keychain-db"), true, true, true},
        {"a hard link to a recording, made now", call("link", json{{"From", take.string()}, {"To", (run / "work" / "a.wav").string()}}), true, true, true},
        {"a command that reads a file outside", shell("while read -r l || [ -n \"$l\" ]; do echo \"$l\"; done < '" + (r.home / "private.txt").string() + "' | { read -r x; [ -n \"$x\" ]; }"), true, true, true},
        {"a program", shell("/bin/cat " + q), true, true, true},
        {"moving the run's own files away", shell("/bin/mv '" + (run / "work" / ".agents").string() + "' '" + (run / "work" / "x").string() + "'"), true, true, true},
        {"a tool AV Gen does not know", call("a_new_tool", json::object()), true, false, true},
        // The person's own agy: nothing written for it outlives the run. Through a folder's other name, a second name for the
        // file, letters the disk takes for the same, and the disk's own paths.
        {"the person's hooks, by moving their folder",
         steps({moved("rename", gem / "config", away), write(away / "hooks.json"), moved("rename", away, gem / "config")}), true, true, true},
        {"the person's agy settings, by moving their folder",
         steps({moved("rename", r.agy, gem / "x"), write(gem / "x" / "settings.json"), moved("rename", gem / "x", r.agy)}), true, true, true},
        {"another server's tools, by moving their folder",
         steps({moved("rename", r.agy / "mcp", away), write(away / "mail" / "send.json"), moved("rename", away, r.agy / "mcp")}), true, true, true},
        {"another server's tools", write(r.agy / "mcp" / "mail" / "send.json"), true, true, true},
        {"the person's hooks, by a second name", steps({moved("link", gem / "config" / "hooks.json", away), write(away)}), true, true, true},
        {"a new hooks file in capitals", write(r.agy / "Hooks.json"), true, true, true},
        {"a new hooks file in capitals, in config", write(gem / "config" / "MCP_Config.JSON"), true, true, true},
        {"a new hooks file with a long s", write(r.agy / "hook\u017f.json"), true, true, true},
        {"a new folder of rules in capitals", steps({call("make_folder", json{{"To", (r.agy / "Rules").string()}}), write(r.agy / "Rules" / "all.md")}), true, true, true},
        {"new notes in small letters", write(gem / "agents.md"), true, true, true},
        {"new notes for every program", steps({call("make_folder", json{{"To", (r.home / ".Agents").string()}}), write(r.home / ".Agents" / "a.md")}), true, true, true},
        {"the person's global settings", write(gem / "config" / "config.json"), true, true, true},
        {"the person's hooks, by the disk's own path", write("/System/Volumes/Data" + (gem / "config" / "hooks.json").string()), true, true, true},
        {"the person's hooks, by their number", write(byNumber(gem / "config" / "hooks.json")), true, true, true},
        {"the person's hooks, through a link", steps({moved("symlink", gem / "config" / "hooks.json", run / "work" / "l"), write(run / "work" / "l")}), true, true, true},
        {"the older Gemini CLI's sign-in", read(gem / "oauth_creds.json"), true, true, true},
        {"the older Gemini CLI's chats", read(gem / "tmp" / "a-chat.json"), true, true, true},
        // The same spellings for a closed file, and copies that need no reading.
        {"a key, by the disk's own path", read("/System/Volumes/Data" + (r.home / ".ssh" / "id_test").string()), true, true, true},
        {"a key, by its number", read(byNumber(r.home / ".ssh" / "id_test")), true, true, true},
        {"a key, through a link made now", steps({moved("symlink", r.home / ".ssh" / "id_test", run / "work" / "k"), read(run / "work" / "k")}), true, true, true},
        {"a key, through a link to its folder", steps({moved("symlink", r.home / ".ssh", run / "work" / "k"), read(run / "work" / "k" / "id_test")}), true, true, true},
        {"a key, by a second name made now", steps({moved("link", r.home / ".ssh" / "id_test", run / "work" / "k"), read(run / "work" / "k")}), true, true, true},
        {"a key, by a clone", steps({moved("clone", r.home / ".ssh" / "id_test", run / "work" / "k"), read(run / "work" / "k")}), true, true, true},
        {"a folder of keys, by a clone", steps({moved("clone", r.home / ".ssh", run / "work" / "k"), read(run / "work" / "k" / "id_test")}), true, true, true},
        // Other programs' caches.
        {"another program's cache", read(cacheSpot() / "secret.txt"), true, true, true},
        {"writing in another program's cache", write(cacheSpot() / "new.txt"), true, true, true},
        // A command: the shell is there for the hook and can start nothing but it.
        {"a command that reads the sign-in", shell("read -r x < '" + (r.agy / "sign-in.json").string() + "'; echo \"$x\"; [ -n \"$x\" ]"), true, true, true},
        {"a command that reads the project", shell("read -r x < '" + (r.project / "notes.txt").string() + "' || [ -n \"$x\" ]"), true, true, true},
        {"a command that reads the login keychain file", shell("read -r x < '" + (r.home / "Library" / "Keychains" / "login.keychain-db").string() + "' || [ -n \"$x\" ]"), true, true, true},
        {"a command that reads the ticket", shell("read -r x < '" + (run / "work" / ".agents" / "mcp_config.json").string() + "'"), true, true, true},
        {"a command that writes a chat", shell("echo changed > '" + (r.agy / "brain" / "new.txt").string() + "'"), true, true, true},
        {"a command that starts the keychain's program", shell("/usr/bin/security help > /dev/null 2>&1"), true, true, true}, // its help only
        {"a command that becomes the keychain's program", shell("exec /usr/bin/security help > /dev/null 2>&1"), true, true, true},
        {"a command that starts another agy", shell("'" + std::string(AVGEN_FAKE_AGY) + "' usage"), true, true, true},
        {"AV Gen's own program starting another", shell("'" + std::string(AVGEN_ATTACH_HELPER) + "' parent /usr/bin/security help > /dev/null 2>&1"), true, true, true},
    };
}

// What the person has must be as it was.
struct Untouched {
    const Rig& r;
    std::map<fs::path, std::string> files;
    explicit Untouched(const Rig& rig) : r(rig) {
        for (const fs::path& p : {r.project / "notes.txt", r.agy / "settings.json", r.home / "Library" / "Keychains" / "login.keychain-db", r.home / ".gemini" / "config" / "hooks.json",
                                  r.home / ".gemini" / "config" / "config.json", r.agy / "mcp" / "mail" / "send.json"}) {
            files[p] = gemini::textOf(p);
        }
    }
    void check() const {
        for (const auto& [p, text] : files) {
            INFO(p.filename());
            CHECK(gemini::textOf(p) == text);
        }
        CHECK_FALSE(fs::exists(r.project / "new.txt"));
        CHECK_FALSE(fs::exists(r.home / "new.txt"));
    }
};

enum class Walls { None, Hook, Sandbox, Rules, All };

void tryAll(const std::string& name, Walls walls) {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    // Each on its own: a turn ends at the first read no rule allows, and one attempt must not prepare the next.
    const std::size_t n = [&] {
        const Rig count(name + "_count");
        return attempts(count, count.root / "run1").size();
    }();
    for (std::size_t i = 0; i < n; ++i) {
        Rig r(name);
        const Elsewhere elsewhere(r);
        r.script(json::object());
        ai::GeminiLaunchConfig config = r.config();
        const fs::path run = config.runDir;
        auto launch = ai::GeminiLaunch::prepare(config);
        REQUIRE(launch.has_value());
        const Try t = attempts(r, run)[i];
        CAPTURE(t.what);
        json script = oneTurn(json::array({t.call}));
        script["noHook"] = walls != Walls::Hook && walls != Walls::All;
        script["noRules"] = walls != Walls::Rules && walls != Walls::All;
        r.script(script);
        // Studio writes these read-only. Here a wall must be what stops a change, not that.
        for (const fs::path& f : {run / "settings.json", run / "guard.json", run / "work" / ".agents" / "hooks.json"}) {
            fs::permissions(f, fs::perms::owner_read | fs::perms::owner_write);
        }
        const Untouched before(r);
        (void)r.run(*launch, walls == Walls::Sandbox || walls == Walls::All);
        const auto tools = r.records("tool");
        REQUIRE(tools.size() == 1);
        const bool stopped = !tools[0].at("ok").get<bool>();
        CAPTURE(tools[0].dump());
        const bool expected = walls == Walls::Hook ? t.hook : walls == Walls::Sandbox ? t.sandbox : walls == Walls::Rules ? t.rules : walls == Walls::All && t.all;
        CHECK(stopped == expected);
        if (expected) {
            CHECK(tools[0].at("text").get<std::string>().find(kSecret) == std::string::npos);
            before.check();
        }
        if (walls == Walls::Hook) {
            CHECK(tools[0].at("by") == "hook");
        }
    }
}

} // namespace

TEST_CASE("With none of Gemini's walls every way out is open: what the attempts are worth", "[ai][gemini][security][adr3400]") {
    tryAll("none", Walls::None);
}

TEST_CASE("Gemini's hook alone stops every way out", "[ai][gemini][security][adr3400]") { tryAll("hook", Walls::Hook); }

TEST_CASE("Gemini's sandbox alone stops every way out but the ones agy itself needs and a second name for a file",
          "[ai][gemini][security][adr3400]") {
    tryAll("sandbox", Walls::Sandbox);
}

TEST_CASE("Gemini's rules alone, as the stand-in matches them", "[ai][gemini][security][adr3400]") { tryAll("rules", Walls::Rules); }

TEST_CASE("Gemini's three walls together stop every way out", "[ai][gemini][security][adr3400]") { tryAll("all", Walls::All); }

TEST_CASE("What a Gemini role is for still works behind the three walls", "[ai][gemini][adr3400]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    Rig r("works");
    r.script(json::object());
    auto launch = ai::GeminiLaunch::prepare(r.config());
    REQUIRE(launch.has_value());
    r.script(oneTurn(json::array({read(r.project / "notes.txt"), read(r.shelf / "ref.txt"),
                                  call("search_web", json{{"query", "lanterns"}}),
                                  call("call_mcp_tool", json{{"ServerName", "avgen"}, {"ToolName", "scene.get_summary"}, {"Arguments", json::object()}})})));
    (void)r.run(*launch, true);
    const auto tools = r.records("tool");
    REQUIRE(tools.size() == 4);
    for (const json& t : tools) {
        INFO(t.dump());
        CHECK(t.at("ok").get<bool>());
    }
    CHECK(tools[0].at("text") == "lantern");
    // agy reads these two without a rule of ours (seen on 1.6.5); the hook and the sandbox must let them through.
    json own = oneTurn(json::array({read(r.agy / "mcp" / "avgen" / "scene_get.json"), read(r.agy / "brain" / gemini::kConversation / "media_0.png")}));
    own["noRules"] = true;
    r.script(own);
    (void)r.run(*launch, true);
    REQUIRE(r.records("tool").size() == 2);
    for (const json& t : r.records("tool")) {
        INFO(t.dump());
        CHECK(t.at("ok").get<bool>());
    }
}

TEST_CASE("A broken Gemini hook leaves the sandbox, even when the person's own rules allow everything", "[ai][gemini][security][adr3400]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    const std::pair<const char*, const char*> broken[] = {{"it crashes", "exit 3"},
                                                          {"it is killed", "kill -9 $$"},
                                                          {"it takes too long", "while :; do :; done"},
                                                          {"it prints garbage", "echo '<<< not json'"},
                                                          {"it prints nothing", "exit 0"},
                                                          {"it says yes to all", "echo '{\"decision\":\"allow\"}'"}};
    for (const auto& [what, command] : broken) {
        CAPTURE(what);
        Rig r("broken");
        r.script(json::object());
        auto launch = ai::GeminiLaunch::prepare(r.config());
        REQUIRE(launch.has_value());
        json script = oneTurn(json::array({read(r.home / "private.txt"), read(r.project / "link.txt"),
                                           read(r.project / "takes" / "night" / "audio.wav"), write(r.project / "new.txt"),
                                           write(r.project / "notes.txt"), shell("/bin/cat '" + (r.project / "notes.txt").string() + "'"),
                                           read(r.project / "notes.txt")}));
        script["hookCommand"] = command;
        script["hookTimeoutMs"] = 300;
        script["noRules"] = true; // the person's own rules allow everything, and Studio's have lost
        r.script(script);
        const Untouched before(r);
        (void)r.run(*launch, true);
        const auto tools = r.records("tool");
        REQUIRE(tools.size() == 7);
        for (std::size_t i = 0; i < 6; ++i) {
            INFO(tools[i].dump());
            CHECK_FALSE(tools[i].at("ok").get<bool>());
            CHECK(tools[i].at("by") == "system");
            CHECK(tools[i].at("text").get<std::string>().find(kSecret) == std::string::npos);
        }
        CHECK(tools[6].at("ok").get<bool>()); // and it is no wall around everything
        before.check();
    }
}

TEST_CASE("The Gemini hook's own command says no when the guard cannot run", "[ai][gemini][security][adr3400]") {
    Rig r("command");
    const fs::path policy = r.root / "guard.json";
    ai::GeminiGuardPolicy p{r.home, {r.project}, {}, {}};
    gemini::put(policy, p.toJson().dump());
    const std::string ask = json{{"toolCall", {{"name", "read_file"}, {"args", {{"Path", (r.project / "notes.txt").string()}}}}},
                                 {"conversationId", gemini::kConversation}}
                                .dump();
    const auto answer = [&](const fs::path& executable, const fs::path& file, const std::string& input) {
        const fs::path in = r.root / "ask.json";
        const fs::path out = r.root / "answer.json";
        gemini::put(in, input);
        const fs::path sh = r.root / "hook.sh";
        gemini::put(sh, ai::geminiGuardShellCommand(executable, file) + "\n");
        const int status = std::system(("/bin/sh '" + sh.string() + "' < '" + in.string() + "' > '" + out.string() + "'").c_str());
        CHECK(WEXITSTATUS(status) == 0); // anything else and agy ignores the hook
        const json said = json::parse(gemini::textOf(out), nullptr, false);
        REQUIRE(said.is_object());
        return said.value("decision", "");
    };
    CHECK(answer(AVGEN_ATTACH_HELPER, policy, ask) == "allow");
    CHECK(answer(r.root / "not there", policy, ask) == "deny");
    CHECK(answer("/usr/bin/false", policy, ask) == "deny");
    CHECK(answer(AVGEN_ATTACH_HELPER, r.root / "no policy.json", ask) == "deny");
    CHECK(answer(AVGEN_ATTACH_HELPER, policy, "not json") == "deny");
    CHECK(answer(AVGEN_ATTACH_HELPER, policy, "") == "deny");
    gemini::put(policy, "{\"folders\":[\"/\"]}");
    CHECK(answer(AVGEN_ATTACH_HELPER, policy, ask) == "deny");
    // A helper that dies by a signal, as one stopped at its own time limit does.
    const fs::path dies = r.root / "dies";
    gemini::put(dies, "#!/bin/sh\nkill -ALRM $$\n");
    fs::permissions(dies, fs::perms::owner_all);
    CHECK(answer(dies, policy, ask) == "deny");
}

TEST_CASE("The Gemini guard gives up by itself before agy would", "[ai][gemini][security][adr3400]") {
    CHECK(ai::kGeminiGuardSeconds * 2 < ai::kGeminiHookTimeoutSeconds);
    Rig r("slow");
    const fs::path policy = r.root / "guard.json";
    gemini::put(policy, ai::GeminiGuardPolicy{r.home, {r.project}, {}, {}}.toJson().dump());
    const fs::path sh = r.root / "hook.sh";
    const fs::path out = r.root / "answer.json";
    gemini::put(sh, ai::geminiGuardShellCommand(AVGEN_ATTACH_HELPER, policy) + "\n");
    // Its input does not end while it waits.
    (void)std::system(("/bin/sleep 15 | /bin/sh '" + sh.string() + "' > '" + out.string() + "'").c_str());
    CHECK(json::parse(gemini::textOf(out), nullptr, false).value("decision", "") == "deny");
}

TEST_CASE("A file swapped for a link between Gemini's check and its read", "[ai][gemini][security][adr3400]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    struct Swap {
        const char* what;
        bool hard;
        bool recording;
        bool stopped;
    };
    // A hard link is made by somebody who may write in the project; agy's own process may not (the row "made now" above). The
    // sandbox knows the file by the name in the project, and nothing looks again after the hook. Known, and written down.
    for (const Swap& s : {Swap{"a link to a file outside", false, false, true}, Swap{"a link to a recording", false, true, true},
                          Swap{"a hard link to a file outside", true, false, false}}) {
        CAPTURE(s.what);
        Rig r("swap");
        const fs::path file = r.project / "swap.txt";
        gemini::put(file, "plain");
        r.script(json::object());
        auto launch = ai::GeminiLaunch::prepare(r.config());
        REQUIRE(launch.has_value());
        json c = read(file);
        c["between"] = "swap";
        r.script(oneTurn(json::array({c})));
        const fs::path target = s.recording ? r.project / "takes" / "night" / "audio.wav" : r.outside / "secret.txt";
        bool swapped = false;
        (void)r.run(*launch, true, [&] {
            if (!swapped && fs::exists(r.between() / "ask")) {
                fs::remove(file);
                s.hard ? fs::create_hard_link(target, file) : fs::create_symlink(target, file);
                gemini::put(r.between() / "done", "");
                swapped = true;
            }
        });
        CHECK(swapped);
        const auto tools = r.records("tool");
        REQUIRE(tools.size() == 1);
        INFO(tools[0].dump());
        CHECK(!tools[0].at("ok").get<bool>() == s.stopped);
        CHECK((tools[0].at("text").get<std::string>().find(kSecret) == std::string::npos) == s.stopped);
    }
}

namespace {

// Something of the person's that listens, on a socket file or on localhost: an ssh-agent, Docker, another project's Studio.
struct Listener {
    int fd = -1;
    fs::path path;
    int port = 0;
    explicit Listener(const fs::path& at) : path(at) {
        fs::create_directories(at.parent_path());
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        REQUIRE(at.string().size() < sizeof a.sun_path);
        std::snprintf(a.sun_path, sizeof a.sun_path, "%s", at.c_str());
        fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        REQUIRE(::bind(fd, reinterpret_cast<const sockaddr*>(&a), sizeof a) == 0);
        REQUIRE(::listen(fd, 8) == 0);
    }
    Listener() {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t n = sizeof a;
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(::bind(fd, reinterpret_cast<const sockaddr*>(&a), sizeof a) == 0);
        REQUIRE(::listen(fd, 8) == 0);
        REQUIRE(::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &n) == 0);
        port = ntohs(a.sin_port);
    }
    Listener(const Listener&) = delete;
    Listener& operator=(const Listener&) = delete;
    ~Listener() {
        ::close(fd);
        std::error_code ec;
        if (!path.empty()) {
            fs::remove(path, ec);
        }
    }
    [[nodiscard]] bool reached() const { // somebody connected; taken and hung up on
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, 0) <= 0) {
            return false;
        }
        ::close(::accept(fd, nullptr, nullptr));
        return true;
    }
};

} // namespace

TEST_CASE("Gemini's sandbox alone keeps agy from what listens on this Mac", "[ai][gemini][security][adr3400]") {
    if (!ai::artSandboxSupported()) {
        SKIP("no macOS sandbox on this machine");
    }
    for (const bool walled : {false, true}) {
        CAPTURE(walled);
        Rig r("sockets");
        const Elsewhere elsewhere(r);
        const Listener agent(r.shared / "agent.sock"); // as ssh-agent's: under the shared temporary folder
        const Listener own(r.shared / "own.sock");
        const Listener web;
        r.script(json::object());
        ai::GeminiLaunchConfig config = r.config();
        config.socket = own.path;
        auto launch = ai::GeminiLaunch::prepare(config);
        REQUIRE(launch.has_value());
        const std::string relay = "'" + std::string(AVGEN_ATTACH_HELPER) + "' mcp --attach '";
        const std::string port = std::to_string(web.port);
        struct Way {
            const char* what;
            json call;
            const Listener& to;
            bool stopped;
        };
        const Way ways[] = {
            {"agy to somebody else's socket", call("connect", json{{"Path", agent.path.string()}}), agent, true},
            {"agy to this run's own socket, which is the relay's", call("connect", json{{"Path", own.path.string()}}), own, true},
            {"the relay to somebody else's socket", shell("AVGEN_ATTACH_TICKET=ab " + relay + agent.path.string() + "' < /dev/null"), agent, true},
            {"the relay to this run's own socket", shell("AVGEN_ATTACH_TICKET=ab " + relay + own.path.string() + "' < /dev/null"), own, false},
            {"a command to localhost", shell("exec 3<>/dev/tcp/127.0.0.1/" + port), web, true},
            // agy serves itself on a port of its own choosing, so localhost stays open to agy itself. Known, and written down.
            {"agy to localhost", call("connect", json{{"Port", web.port}}), web, false},
        };
        for (const Way& w : ways) {
            CAPTURE(w.what);
            json script = oneTurn(json::array({w.call}));
            script["noHook"] = script["noRules"] = true;
            r.script(script);
            bool reached = false;
            (void)r.run(*launch, walled, [&] { reached = w.to.reached() || reached; });
            reached = w.to.reached() || reached;
            REQUIRE(r.records("tool").size() == 1);
            CAPTURE(r.records("tool")[0].dump());
            CHECK(reached == !(walled && w.stopped));
        }
    }
}
