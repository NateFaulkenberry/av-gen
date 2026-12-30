#include "ai/gemini_launch.hpp"

#include "ai/art_sandbox.hpp"
#include "ai/file_access.hpp"
#include "ai/gemini_sandbox.hpp"
#include "ai/gemini_stream.hpp"
#include "ai/run_processes.hpp"
#include "api/attach_endpoint.hpp"
#include "core/log.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <mutex>
#include <set>
#include <string_view>
#include <tuple>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace avgen::ai {
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

constexpr const char* kSilent = "agy did not answer in time";

Result<void> writeNew(const fs::path& path, const std::string& text, mode_t mode) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (fd < 0) {
        return fail("Gemini: cannot write '{}': {}", path.filename().string(), std::strerror(errno));
    }
    std::size_t done = 0;
    while (done < text.size()) {
        const ssize_t n = ::write(fd, text.data() + done, text.size() - done);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        done += static_cast<std::size_t>(n);
    }
    ::close(fd);
    if (done < text.size()) {
        return fail("Gemini: cannot write '{}'", path.filename().string());
    }
    return {};
}

std::string readAll(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// Only what a program needs to run at all: no key, no token, nothing of another tool's.
std::vector<std::string> environmentFor(const GeminiLaunchConfig& config) {
    std::vector<std::pair<std::string, std::string>> vars;
    for (const char* name : {"USER", "LOGNAME", "SHELL", "LANG", "LC_ALL", "LC_CTYPE", "__CF_USER_TEXT_ENCODING", "HTTP_PROXY",
                             "HTTPS_PROXY", "NO_PROXY", "http_proxy", "https_proxy", "no_proxy", "SSL_CERT_FILE", "SSL_CERT_DIR"}) {
        if (const char* v = std::getenv(name); v != nullptr) {
            vars.emplace_back(name, v);
        }
    }
    vars.insert(vars.end(), config.extraEnvironment.begin(), config.extraEnvironment.end());
    vars.emplace_back("HOME", config.home.string());
    vars.emplace_back("PATH", "/usr/bin:/bin:/usr/sbin:/sbin");
    vars.emplace_back("TMPDIR", (config.runDir / "tmp").string() + "/");
    vars.emplace_back("PWD", (config.runDir / "work").string()); // the hook's shell cannot look for it: it reads nothing around it
    vars.emplace_back("AGY_CLI_DISABLE_AUTO_UPDATE", "1"); // in the runs Studio starts, never the person's own
    std::vector<std::string> out;
    out.reserve(vars.size());
    for (const auto& [name, value] : vars) {
        out.push_back(name + "=" + value);
    }
    return out;
}

// The role's text is the body of a file whose head is YAML between two `---` lines.
std::string roleFile(const std::string& text) {
    return fmt::format("---\nname: {}\ndescription: AV Gen's assistant.\nmainAgent: true\nsubagent: false\n---\n{}\n", kGeminiAgent, text);
}

const json* commandData(const json& answer, const char* command, const char* key) {
    if (!answer.is_object() || answer.value("status", json()) != "SUCCESS") {
        return nullptr;
    }
    const auto c = answer.find("command");
    if (c == answer.end() || !c->is_object() || c->value("name", json()) != command) {
        return nullptr;
    }
    const auto d = c->find("data");
    if (d == c->end() || !d->is_object() || d->size() != 1 || !d->contains(key)) {
        return nullptr;
    }
    return &(*d)[key];
}

// The same strings, each once, in any order. False for anything that is not a list of strings.
bool sameRules(const json& given, const std::vector<std::string>& wanted) {
    if (!given.is_array()) {
        return false;
    }
    std::vector<std::string> have;
    for (const json& r : given) {
        if (!r.is_string()) {
            return false;
        }
        have.push_back(r.get<std::string>());
    }
    std::vector<std::string> want = wanted;
    std::sort(have.begin(), have.end());
    std::sort(want.begin(), want.end());
    return have == want;
}

bool rulesAre(const json& entry, const GeminiExpected& expected) {
    return entry.contains("allow") && sameRules(entry["allow"], expected.allow) && entry.contains("deny") &&
           sameRules(entry["deny"], expected.deny);
}

pid_t spawnGroup(const std::vector<std::string>& argv, const std::vector<std::string>& environment, const fs::path& cwd, int in, int out,
                 int err, int& error) {
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, in, STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, out, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, err, STDERR_FILENO);
#if defined(__APPLE__) && defined(__MAC_OS_X_VERSION_MIN_REQUIRED) && __MAC_OS_X_VERSION_MIN_REQUIRED >= 260000
    posix_spawn_file_actions_addchdir(&actions, cwd.c_str());
#else
    posix_spawn_file_actions_addchdir_np(&actions, cwd.c_str());
#endif
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    short flags = POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    posix_spawnattr_setflags(&attr, flags);
    posix_spawnattr_setpgroup(&attr, 0);
    sigset_t none;
    sigemptyset(&none);
    posix_spawnattr_setsigmask(&attr, &none);
    sigset_t defaults;
    sigemptyset(&defaults);
    for (const int s : {SIGINT, SIGPIPE, SIGTERM}) {
        sigaddset(&defaults, s);
    }
    posix_spawnattr_setsigdefault(&attr, &defaults);
    std::vector<char*> a;
    std::vector<char*> e;
    for (const std::string& s : argv) {
        a.push_back(const_cast<char*>(s.c_str()));
    }
    for (const std::string& s : environment) {
        e.push_back(const_cast<char*>(s.c_str()));
    }
    a.push_back(nullptr);
    e.push_back(nullptr);
    pid_t pid = -1;
    error = ::posix_spawn(&pid, a[0], &actions, &attr, a.data(), e.data());
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    return error == 0 ? pid : -1;
}

struct Pipe {
    int read = -1;
    int write = -1;
    bool open() {
        int p[2];
        if (::pipe(p) != 0) {
            return false;
        }
        read = p[0];
        write = p[1];
        (void)::fcntl(read, F_SETFD, FD_CLOEXEC);
        (void)::fcntl(write, F_SETFD, FD_CLOEXEC);
        return true;
    }
    static void shut(int& fd) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
    int take(int& fd) { return std::exchange(fd, -1); }
    ~Pipe() {
        shut(read);
        shut(write);
    }
};

} // namespace

std::vector<int> proxyPorts(const std::vector<std::string>& environment) {
    std::vector<int> out;
    for (const std::string& e : environment) {
        const std::size_t eq = e.find('=');
        std::string name = e.substr(0, eq);
        std::ranges::transform(name, name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (eq == std::string::npos || (name != "http_proxy" && name != "https_proxy")) {
            continue;
        }
        std::string at = e.substr(eq + 1); // [scheme://][user:password@]host[:port][/]
        const bool tls = at.starts_with("https://");
        if (const std::size_t s = at.find("://"); s != std::string::npos) {
            at.erase(0, s + 3);
        }
        at = at.substr(0, at.find('/'));
        at = at.substr(at.rfind('@') == std::string::npos ? 0 : at.rfind('@') + 1);
        if (at.empty()) {
            continue;
        }
        const std::size_t colon = at.rfind(':');
        const bool given = colon != std::string::npos && at.find(']', colon) == std::string::npos;
        const std::string digits = given ? at.substr(colon + 1) : "";
        int port = tls ? 443 : 80;
        if (given) {
            if (digits.empty() || digits.size() > 5 || !std::ranges::all_of(digits, [](unsigned char c) { return std::isdigit(c) != 0; })) {
                continue;
            }
            port = std::stoi(digits);
        }
        if (port > 0 && port < 65536 && std::ranges::find(out, port) == out.end()) {
            out.push_back(port);
        }
    }
    return out;
}

// ---- what agy answers -------------------------------------------------------------------------------------------------

std::string checkGeminiPermissions(const json& answer, const GeminiExpected& expected) {
    const json* list = commandData(answer, "permissions", "permissions");
    if (list == nullptr || !list->is_array()) {
        return "/permissions could not be read";
    }
    bool ours = false;
    for (const json& entry : *list) {
        if (!entry.is_object() || !entry.contains("scope") || !entry["scope"].is_string()) {
            return "/permissions could not be read";
        }
        const std::string scope = entry["scope"].get<std::string>();
        if (scope == "global" && !ours) {
            if (entry.size() != 3 || !rulesAre(entry, expected)) {
                return "the rules are not AV Gen's";
            }
            ours = true;
        } else if ((scope != "project" && scope != "shared") || entry.size() != 1) {
            return "there are rules besides AV Gen's (" + scope + ")";
        }
    }
    return ours ? std::string{} : "AV Gen's rules are not in force";
}

namespace {
// Null, empty or off. A number is none of these: 0 can mean "no limit".
bool isOff(const json& v) { return v.is_null() || v == false || v == "" || v == "off" || (v.is_structured() && v.empty()); }
// 1.6.6 added it, with "status": how agy's own list of agents is grouped, by its name. Google's documentation doesn't have it.
bool isGrouping(const std::string& key, const json& v) {
    if (key != "agentViewGrouping" || !v.is_string()) {
        return false;
    }
    const std::string& word = v.get_ref<const std::string&>();
    return !word.empty() && word.size() <= 20 &&
           std::ranges::all_of(word, [](unsigned char c) { return std::isalpha(c) != 0 || c == '-' || c == '_'; });
}
} // namespace

std::string checkGeminiConfig(const json& answer, const GeminiExpected& expected, std::string* noted) {
    const json* config = commandData(answer, "config", "config");
    if (config == nullptr || !config->is_object()) {
        return "/config could not be read";
    }
    // Every setting 1.6.5 reports. One more or one less is another version's, and nobody has read what it does. A new one may be
    // there when it is off, and one of `kLooks` may be gone.
    static const std::set<std::string> kKnown{
        "agentMode",         "agentViewOnStart",   "allowNonWorkspaceAccess", "altScreenMode",        "artifactReviewPolicy",
        "bots",              "clearScrollbackOnResize", "colorScheme",        "copyOnSelect",         "customModelsConfig",
        "darkColorScheme",   "disableSlashCommands", "editor",                "editorMode",           "enableTerminalSandbox",
        "gcp",               "hideActiveItems",    "historySize",             "lightColorScheme",     "model",
        "modelProvider",     "notifications",      "orchestrator",            "permissions",          "pickerGrouping",
        "queuedMessages",    "runningLightSpeed",  "sandboxProxy",            "seasonalThemesOff",    "seasonalThemesOptIn",
        "sharedServer",      "showFeedbackSurvey", "showHeadlessSessions",    "showThinking",         "showTips",
        "statusLine",        "terminalTitle",      "title",                   "toolPermission",       "trustedWorkspaces",
        "usageIndicators",   "useG1Credits",       "useTerminalCursor",       "verbosity",            "vimInsertFirst"};
    static const std::set<std::string> kLooks{
        "altScreenMode",  "clearScrollbackOnResize", "colorScheme",       "copyOnSelect",        "darkColorScheme", "editorMode",
        "hideActiveItems", "historySize",            "lightColorScheme",  "pickerGrouping",      "runningLightSpeed",
        "seasonalThemesOff", "seasonalThemesOptIn",  "showFeedbackSurvey", "showThinking",       "showTips",        "terminalTitle",
        "title",          "usageIndicators",         "useTerminalCursor", "vimInsertFirst"};
    // All of them, so that one look at the log says what to read in a new version.
    std::string added;
    std::string gone;
    std::string other;
    std::string off;
    std::string looks;
    const auto name = [](std::string& list, const std::string& key) {
        std::string shown;
        for (const char c : key.substr(0, 60)) {
            shown += std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-' || c == '.' ? c : '?';
        }
        list += (list.empty() ? "" : ", ") + shown;
    };
    for (const auto& [key, value] : config->items()) {
        if (!kKnown.contains(key) && !isGrouping(key, value)) {
            name(isOff(value) ? off : added, key);
        }
    }
    for (const std::string& key : kKnown) {
        if (!config->contains(key)) {
            name(kLooks.contains(key) ? looks : gone, key);
        }
    }
    const std::pair<const char*, json> wanted[] = {{"agentMode", ""}, {"allowNonWorkspaceAccess", false}, {"toolPermission", "request-review"},
                                                   {"useG1Credits", false}, {"sharedServer", "off"}};
    for (const auto& [key, value] : wanted) {
        if (config->contains(key) && (*config)[key] != value) {
            name(other, key);
        }
    }
    for (const char* key : {"modelProvider", "customModelsConfig", "bots", "orchestrator", "sandboxProxy", "statusLine", "trustedWorkspaces"}) {
        const json v = config->value(key, json());
        if (!v.is_null() && v != "" && !(v.is_structured() && v.empty())) {
            name(other, key);
        }
    }
    if (const json rules = config->value("permissions", json()); config->contains("permissions") &&
                                                                 !(rules.is_object() && rules.size() == 2 && rulesAre(rules, expected))) {
        name(other, "permissions");
    }
    if (noted != nullptr) {
        *noted = (off.empty() ? "" : "new settings, all off: " + off) + (off.empty() || looks.empty() ? "" : "; ") +
                 (looks.empty() ? "" : "missing settings, of its looks only: " + looks);
    }
    std::string out;
    for (const auto& [what, list] : {std::pair{"new settings: ", &added}, std::pair{"missing settings: ", &gone},
                                     std::pair{"settings not as AV Gen needs them: ", &other}}) {
        if (!list->empty()) {
            out += (out.empty() ? "" : "; ") + std::string(what) + *list;
        }
    }
    return out;
}

std::string checkGeminiHooks(const json& answer, const GeminiExpected& expected) {
    const json* hooks = commandData(answer, "hooks", "hooks");
    if (hooks == nullptr || !hooks->is_array()) {
        return "/hooks could not be read";
    }
    if (hooks->size() != 1) {
        return hooks->empty() ? "AV Gen's hook is not in force" : "there are hooks besides AV Gen's";
    }
    const json wanted{{"name", "avgen-guard"},
                      {"enabled", true},
                      {"source", expected.hooksFile.string()},
                      {"actions", json::array({json{{"event", "PreToolUse"},
                                                    {"matcher", "*"},
                                                    {"type", "command"},
                                                    {"command", expected.hookCommand},
                                                    {"timeout_seconds", kGeminiHookTimeoutSeconds}}})}};
    return (*hooks)[0] == wanted ? std::string{} : "the hook is not AV Gen's";
}

std::string checkGeminiInit(const json& line, const GeminiExpected& expected) {
    const auto init = parseGeminiInit(line);
    if (!init) {
        return "the first line could not be read";
    }
    if (init->agent != kGeminiAgent) {
        return "another agent answered";
    }
    if (init->model != expected.model) {
        return "another model answered";
    }
    if (init->permissionMode != "request-review") {
        return "another permission mode is in force";
    }
    return fs::path(init->cwd) == expected.work ? std::string{} : "it runs in another folder";
}

// ---- whose program it is, and what a person reads ---------------------------------------------------------------------

std::string geminiSaid(std::string_view sentence, bool claudeToo) {
    return std::string(sentence) + (claudeToo ? ", and Claude still works." : ".");
}

std::string geminiUnchecked(std::string_view version, bool claudeToo) {
    return geminiSaid(fmt::format("Google has updated Antigravity CLI to {}, and AV Gen hasn't checked it yet. Gemini is paused until it has. "
                                  "Your chat is safe",
                                  version),
                      claudeToo);
}

std::vector<std::string> codesignCommand(const fs::path& program, const std::string& requirement) {
    return {"/usr/bin/codesign", "--verify", "--strict", "-R=" + requirement, program.string()};
}

bool codeSatisfies(const fs::path& program, const std::string& requirement) {
    struct stat s {};
    if (::stat(program.c_str(), &s) != 0) {
        return false;
    }
    using Seen = std::tuple<std::string, std::string, dev_t, ino_t, off_t, time_t, long, time_t, long>;
#ifdef __APPLE__
    const Seen now{program.string(), requirement, s.st_dev, s.st_ino, s.st_size, s.st_mtimespec.tv_sec, s.st_mtimespec.tv_nsec, s.st_ctimespec.tv_sec, s.st_ctimespec.tv_nsec};
#else
    const Seen now{program.string(), requirement, s.st_dev, s.st_ino, s.st_size, s.st_mtim.tv_sec, s.st_mtim.tv_nsec, s.st_ctim.tv_sec, s.st_ctim.tv_nsec};
#endif
    static std::mutex mutex;
    static Seen good;
    {
        const std::lock_guard lock(mutex);
        if (good == now) {
            return true;
        }
    }
    const int null = ::open("/dev/null", O_RDWR | O_CLOEXEC);
    if (null < 0) {
        return false;
    }
    int error = 0;
    const pid_t pid = spawnGroup(codesignCommand(program, requirement), {"PATH=/usr/bin:/bin:/usr/sbin:/sbin"}, "/", null, null, null, error);
    ::close(null);
    if (pid < 0) {
        return false;
    }
    int status = 0;
    pid_t gone = 0;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while ((gone = ::waitpid(pid, &status, WNOHANG)) == 0 && std::chrono::steady_clock::now() < until) {
        ::usleep(5000);
    }
    if (gone != pid) {
        (void)::killpg(pid, SIGKILL);
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        return false;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return false;
    }
    const std::lock_guard lock(mutex);
    good = now;
    return true;
}

// ---- the launch -------------------------------------------------------------------------------------------------------

Result<void> GeminiLaunchConfig::validate() const {
    const std::pair<const fs::path*, const char*> absolute[] = {
        {&executable, "program"}, {&home, "home folder"}, {&runDir, "run folder"}, {&projectDir, "project folder"},
        {&helper, "helper"},      {&socket, "socket"}};
    for (const auto& [path, what] : absolute) {
        if (!path->is_absolute()) {
            return fail("Gemini: the {} is not an absolute path", what);
        }
    }
    if (!model.starts_with("gemini-") ||
        !std::all_of(model.begin(), model.end(), [](unsigned char c) { return std::isalnum(c) != 0 || c == '-' || c == '.'; })) {
        return fail("Gemini: '{}' is not a Gemini model", model);
    }
    if (!isGeminiServer(server)) {
        return fail("Gemini: '{}' is not a name for AV Gen's server", server);
    }
    if (ticket.empty()) {
        return fail("Gemini: there is no ticket for AV Gen's tools");
    }
    if (!conversation.empty() &&
        !std::all_of(conversation.begin(), conversation.end(), [](unsigned char c) { return std::isalnum(c) != 0 || c == '-'; })) {
        return fail("Gemini: that is not a conversation's id");
    }
    if (!artSandboxSupported()) {
        return fail("Gemini needs macOS's sandbox, which is not available on this machine");
    }
    return {};
}

Result<GeminiLaunch> GeminiLaunch::prepare(GeminiLaunchConfig config) {
    if (auto ok = config.validate(); !ok) {
        return std::unexpected(ok.error());
    }
    if (!codeSatisfies(config.executable, config.signer)) {
        log::warn("gemini: not started; the program is not signed by Google");
        return fail("{}", geminiSaid(kGeminiNotGoogles, config.claudeToo));
    }
    std::error_code ec;
    const fs::path run = fs::canonical(config.runDir, ec);
    if (ec || !fs::is_empty(run, ec) || ec) {
        return fail("Gemini: the run folder is not an empty folder");
    }
    config.runDir = run;
    if (::chmod(run.c_str(), 0700) != 0) {
        return fail("Gemini: the run folder cannot be closed to others");
    }
    const fs::path work = run / "work";
    for (const fs::path& d : {work, work / ".agents", work / ".agents" / "agents", run / "tmp", run / "log"}) {
        if (!fs::create_directory(d, ec) || ec) {
            return fail("Gemini: the run folder cannot be written");
        }
    }

    // The folders the model may read. A name the rules cannot carry, and any part of agy's own folder, is left out: the
    // hook then says no with a reason, and AV Gen's own tools still show the project.
    const fs::path agy = config.home / ".gemini";
    std::vector<fs::path> folders;
    std::vector<fs::path> asked{config.projectDir};
    asked.insert(asked.end(), config.readableFolders.begin(), config.readableFolders.end());
    for (const fs::path& f : asked) {
        const fs::path real = fs::canonical(f, ec);
        if (!ec && rulePathSafe(real.string()) && !pathWithin(real, agy) && !pathWithin(agy, real) && !pathWithin(config.home, real) &&
            std::find(folders.begin(), folders.end(), real) == folders.end()) {
            folders.push_back(real);
        }
    }
    const fs::path project = fs::canonical(config.projectDir, ec);
    if (ec) {
        return fail("Gemini: the project folder is not there");
    }

    // agy may write only this server's folder in there, so the folder that holds it is made here when it is missing.
    const fs::path notes = agy / "antigravity-cli" / "mcp";
    fs::create_directories(notes / config.server, ec);
    if (ec || ::access(notes.c_str(), X_OK) != 0 || ::access((notes / config.server).c_str(), R_OK | W_OK | X_OK) != 0) {
        log::warn("gemini: not started; agy's folder for the tools of a server cannot be written");
        return fail("{}", geminiSaid(kGeminiNoToolFolder, config.claudeToo));
    }

    GeminiLaunch out;
    out.work_ = work;
    out.resumes_ = !config.conversation.empty();
    out.claudeToo_ = config.claudeToo;
    GeminiExpected& want = out.expected_;
    want.work = work;
    want.model = config.model;
    want.hooksFile = work / ".agents" / "hooks.json";
    want.hookCommand = geminiGuardShellCommand(config.helper, run / "guard.json");
    want.allow = {fmt::format("mcp({}/*)", config.server), "read_url(*)"};
    want.deny = {"command(*)", "write_file(*)", "execute_url(*)"};
    for (const fs::path& f : folders) {
        want.allow.push_back(fmt::format("read_file({})", f.string()));
        want.deny.push_back(fmt::format("read_file({})", (f / "takes").string()));
    }
    for (const std::string& c : config.closed) {
        if (rulePathSafe(c)) {
            want.deny.push_back(fmt::format("read_file({})", c));
        }
    }
    for (const std::string& t : config.toolsOff) {
        want.deny.push_back(fmt::format("mcp({}/{})", config.server, t));
    }

    GeminiGuardPolicy policy{config.home, folders, config.closed, {}, config.server};
    for (const fs::path& f : folders) {
        policy.shut.push_back(f / "takes");
    }
    GeminiSandbox box;
    box.home = config.home;
    box.run = run;
    box.executable = config.executable;
    box.helper = config.helper;
    box.folders = folders;
    box.closed = config.closed;
    box.temp = systemTempFolder();
    box.cache = systemCacheFolder();
    box.socket = config.socket;
    box.server = config.server;
    out.environment_ = environmentFor(config);
    box.proxyPorts = proxyPorts(out.environment_);
    out.mark_ = config.mark.empty() ? newRunMark() : config.mark;
    box.mark = out.mark_;
    auto profile = geminiSandboxProfile(box);
    if (!profile) {
        return std::unexpected(profile.error());
    }

    json relay = config.relayArguments;
    relay.push_back(config.socket.string());
    json server{{"command", config.helper.string()},
                {"args", std::move(relay)},
                {"env", json{{api::kAttachTicketEnv, config.ticket}}},
                {"timeoutSeconds", -1}}; // a render, or a question to the person, can take long
    if (!config.toolsOff.empty()) {
        server["disabledTools"] = config.toolsOff;
    }
    const json hooks{{"avgen-guard",
                      json{{"enabled", true},
                           {"PreToolUse", json::array({json{{"matcher", "*"},
                                                            {"hooks", json::array({json{{"type", "command"},
                                                                                        {"command", want.hookCommand},
                                                                                        {"timeout", kGeminiHookTimeoutSeconds}}})}}})}}}};
    const json settings{{"permissions", json{{"allow", want.allow}, {"deny", want.deny}}},
                        {"allowNonWorkspaceAccess", false},
                        {"agentMode", ""},
                        {"useG1Credits", false}};
    out.files_ = {{work / ".agents" / "mcp_config.json", json{{"mcpServers", json{{config.server, std::move(server)}}}}.dump(2) + "\n"},
                  {want.hooksFile, hooks.dump(2) + "\n"},
                  {work / ".agents" / "agents" / (std::string(kGeminiAgent) + ".md"), roleFile(config.roleText)},
                  {run / "settings.json", settings.dump(2) + "\n"},
                  {run / "guard.json", policy.toJson().dump(2) + "\n"},
                  {run / "agy.sb", *profile}};
    for (const auto& [path, text] : out.files_) {
        if (auto w = writeNew(path, text, 0400); !w) {
            return std::unexpected(w.error());
        }
    }

    out.asking_ = sandboxedArgv(run / "agy.sb", {config.executable.string(), "--no-server", "--settings", (run / "settings.json").string(),
                                                 "--agent", kGeminiAgent, "--model", config.model, "--log-file",
                                                 (run / "log" / "agy.log").string()});
    out.usage_ = sandboxedArgv(run / "agy.sb", {config.executable.string(), "--log-file", (run / "log" / "usage.log").string(), "usage", "--json"});
    out.status_ = sandboxedArgv(run / "agy.sb", {config.executable.string(), "login", "--status"});
    out.version_ = sandboxedArgv(run / "agy.sb", {config.executable.string(), "--version"});
    out.argv_ = out.asking_;
    out.argv_.insert(out.argv_.end(), {"--disable-slash-commands", "--input-format", "stream-json", "--output-format", "stream-json"});
    if (out.resumes_) {
        out.argv_.insert(out.argv_.end(), {"--conversation", config.conversation});
    }

    std::string noted;
    using Check = std::function<std::string(const json&, const GeminiExpected&)>;
    const Check settingsCheck = [&noted](const json& answer, const GeminiExpected& e) { return checkGeminiConfig(answer, e, &noted); };
    const std::array<std::pair<const char*, Check>, 3> questions{
        {{"/permissions", checkGeminiPermissions}, {"/config", settingsCheck}, {"/hooks", checkGeminiHooks}}};
    std::vector<std::future<Result<json>>> answers;
    for (const auto& q : questions) {
        answers.push_back(std::async(std::launch::async, [&out, name = std::string(q.first), limit = config.checkTimeout] { 
            std::vector<std::string> argv = out.asking_;
            argv.insert(argv.end(), {"--output-format", "json", "-p", name});
            return out.ask(std::move(argv), limit);
        }));
    }
    std::string wrong;
    bool answered = true;
    bool failed = false; // one had no answer that could be read
    for (std::size_t i = 0; i < questions.size(); ++i) {
        const auto answer = answers[i].get();
        const std::string why = answer ? questions[i].second(*answer, want) : answer.error().message;
        if (!why.empty()) {
            wrong += fmt::format("{}{}: {}", wrong.empty() ? "" : "; ", questions[i].first, why);
            failed = failed || !answer;
            answered = answered && (answer || answer.error().message != kSilent);
        }
    }
    if (!wrong.empty()) {
        const bool signedOut = failed && out.signedOut();
        log::warn("gemini: not started; {}{}", wrong, signedOut ? " (nobody is signed in)" : "");
        (void)stopRunProcesses({out.mark_, false, {}, -1});
        if (signedOut) {
            return fail("{}", kGeminiSignedOut);
        }
        return fail("{}", answered ? out.refusal() : geminiSaid(kGeminiNoAnswer, config.claudeToo));
    }
    if (!noted.empty()) {
        log::info("gemini: this version of agy differs from {}, and may run; {}", kGeminiCheckedVersions.back(), noted);
    }
    return out;
}

Result<json> GeminiLaunch::usage() const { return ask(usage_, std::chrono::seconds{15}); }

bool GeminiLaunch::signedOut() const {
    int code = -1;
    (void)ask(status_, std::chrono::seconds{10}, &code);
    return code == 1; // agy's own: 0 signed in, 1 not. Any other end says nothing about the sign-in
}

std::string GeminiLaunch::refusal() const {
    const auto said = run(version_, std::chrono::seconds{10}); // "1.6.5" or "agy version 1.6.5"
    std::string version;
    if (said) {
        const std::size_t at = said->find_first_of("0123456789");
        const std::size_t end = at == std::string::npos ? at : std::min(said->find_first_not_of("0123456789.", at), at + 20);
        version = at == std::string::npos ? std::string{} : said->substr(at, end - at);
    }
    const bool checked = std::ranges::any_of(kGeminiCheckedVersions, [&](const char* v) { return version == v; });
    return version.empty() || checked ? geminiSaid(kGeminiRefused, claudeToo_) : geminiUnchecked(version, claudeToo_);
}

Result<json> GeminiLaunch::ask(std::vector<std::string> argv, std::chrono::milliseconds limit, int* code) const {
    const auto text = run(std::move(argv), limit, code);
    if (!text) {
        return std::unexpected(text.error());
    }
    json answer = json::parse(*text, nullptr, false);
    if (answer.is_discarded()) {
        return fail("the answer could not be read");
    }
    return answer;
}

Result<std::string> GeminiLaunch::run(std::vector<std::string> argv, std::chrono::milliseconds limit, int* code) const {
    Pipe out;
    const int null = ::open("/dev/null", O_RDWR | O_CLOEXEC);
    if (null < 0 || !out.open()) {
        if (null >= 0) {
            ::close(null);
        }
        return fail("agy could not be asked");
    }
    int error = 0;
    const pid_t pid = spawnGroup(argv, environment_, work_, null, out.write, null, error);
    ::close(null);
    Pipe::shut(out.write);
    if (pid < 0) {
        return fail("agy could not be started: {}", std::strerror(error));
    }
    const auto until = std::chrono::steady_clock::now() + limit;
    std::string text;
    bool ended = false;
    constexpr std::size_t kMost = 4 * 1024 * 1024;
    while (!ended && text.size() < kMost) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
        pollfd p{out.read, POLLIN, 0};
        if (left <= 0 || ::poll(&p, 1, static_cast<int>(left)) == 0) {
            break;
        }
        char chunk[8192];
        const ssize_t n = ::read(out.read, chunk, sizeof chunk);
        if (n > 0) {
            text.append(chunk, static_cast<std::size_t>(n));
        } else if (n == 0 || errno != EINTR) {
            ended = true;
        }
    }
    int status = 0;
    pid_t gone = 0;
    while (ended && (gone = ::waitpid(pid, &status, WNOHANG)) == 0 && std::chrono::steady_clock::now() < until) {
        ::usleep(5000);
    }
    if (gone != pid) { // it still runs: its group is this question's own
        (void)::killpg(pid, SIGKILL);
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        return fail("{}", kSilent);
    }
    if (code != nullptr && WIFEXITED(status)) {
        *code = WEXITSTATUS(status);
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return fail("agy ended with an error");
    }
    return text;
}

Result<GeminiLaunch::Child> GeminiLaunch::start() const {
    for (const auto& [path, text] : files_) {
        if (readAll(path) != text) {
            return fail("Gemini was not started: {} changed after AV Gen had checked it. Try again.", path.filename().string());
        }
    }
    Pipe in;
    Pipe out;
    Pipe err;
    if (!in.open() || !out.open() || !err.open()) {
        return fail("Gemini could not be started: {}", std::strerror(errno));
    }
#ifdef F_SETNOSIGPIPE
    (void)::fcntl(in.write, F_SETNOSIGPIPE, 1);
#endif
    int error = 0;
    Child child;
    child.pid = spawnGroup(argv_, environment_, work_, in.read, out.write, err.write, error);
    if (child.pid < 0) {
        return fail("Gemini could not be started: {}", std::strerror(error));
    }
    child.in = in.take(in.write);
    child.out = out.take(out.read);
    child.err = err.take(err.read);
    return child;
}

} // namespace avgen::ai
