#include "app/claude_accounts.hpp"

#include "ai/claude_env.hpp"

#include "core/log.hpp"

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <random>
#include <sstream>
#include <system_error>
#include <thread>
#include <utility>

namespace avgen::app::claude {

using nlohmann::json;
namespace fs = std::filesystem;

namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string trim(std::string_view s) {
    std::size_t b = 0;
    std::size_t e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b])) != 0) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])) != 0) --e;
    return std::string(s.substr(b, e - b));
}

bool isExecutableFile(const fs::path& p) {
    std::error_code ec;
    return !p.empty() && fs::is_regular_file(p, ec) && ::access(p.c_str(), X_OK) == 0;
}

// A child's message, made safe to show: the last non-empty line, unless it carries a URL or anything credential-shaped.
std::string safeLastLine(const std::string& output) {
    std::istringstream in(output);
    std::string line;
    std::string last;
    while (std::getline(in, line)) {
        if (const std::string t = trim(line); !t.empty()) {
            last = t;
        }
    }
    if (last.empty() || last.find("http") != std::string::npos || looksLikeCredential(last)) {
        return {};
    }
    return last.size() > 160 ? last.substr(0, 160) + "..." : last;
}

std::optional<std::chrono::system_clock::time_point> parseExpiry(const json& v) {
    using namespace std::chrono;
    if (v.is_number()) {
        const double n = v.get<double>();
        if (n <= 0) return std::nullopt;
        // Milliseconds since the epoch are 13 digits today; seconds are 10.
        const auto ms = static_cast<std::int64_t>(n > 1e11 ? n : n * 1000.0);
        return system_clock::time_point(milliseconds(ms));
    }
    if (v.is_string()) {
        // ISO-8601, UTC: 2026-12-01T10:20:30(.123)Z. Anything else is not trusted as a date.
        const std::string s = v.get<std::string>();
        std::tm tm{};
        int y = 0, mo = 0, d = 0, h = 0, mi = 0, sec = 0;
        if (std::sscanf(s.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &sec) != 6) {
            return std::nullopt;
        }
        tm.tm_year = y - 1900;
        tm.tm_mon = mo - 1;
        tm.tm_mday = d;
        tm.tm_hour = h;
        tm.tm_min = mi;
        tm.tm_sec = sec;
        const std::time_t t = ::timegm(&tm);
        if (t < 0) return std::nullopt;
        return system_clock::from_time_t(t);
    }
    return std::nullopt;
}

std::string organisationOf(const json& doc) {
    for (const char* key : {"orgName", "organizationName", "organisationName", "organization", "organisation"}) {
        const auto it = doc.find(key);
        if (it == doc.end()) continue;
        if (it->is_string()) return it->get<std::string>();
        if (it->is_object()) {
            if (const auto n = it->find("name"); n != it->end() && n->is_string()) return n->get<std::string>();
        }
    }
    return {};
}

Result<void> checkNoCredential(const json& node, const std::string& where) {
    if (node.is_object()) {
        for (const auto& [key, value] : node.items()) {
            if (keyNamesCredential(key)) {
                return fail("settings '{}' carries a credential-shaped field '{}': Studio never stores a Claude "
                            "credential (Claude Code keeps its own)",
                            where, key);
            }
            if (auto r = checkNoCredential(value, where + "." + key); !r) return r;
        }
    } else if (node.is_array()) {
        for (const auto& value : node) {
            if (auto r = checkNoCredential(value, where); !r) return r;
        }
    } else if (node.is_string() && looksLikeCredential(node.get<std::string>())) {
        return fail("settings '{}' holds a credential-shaped value: Studio never stores a Claude credential", where);
    }
    return {};
}

} // namespace

std::string agentModelName(std::string_view model) {
    std::string out(model);
    if (!out.empty() && std::find(kAgentModels.begin(), kAgentModels.end(), model) != kAgentModels.end()) {
        out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    }
    return out;
}

// ---- settings --------------------------------------------------------------------------------------------------------

bool keyNamesCredential(std::string_view key) {
    const std::string k = lower(key);
    for (const char* bad : {"token", "secret", "apikey", "api_key", "api-key", "oauth", "password", "credential",
                            "refresh", "bearer", "access", "cookie", "session_key", "sessionkey", "authorization"}) {
        if (k.find(bad) != std::string::npos) return true;
    }
    return false;
}

bool looksLikeCredential(std::string_view text) {
    const std::string t = trim(text);
    const std::string l = lower(t);
    if (l.starts_with("sk-ant-") || l.starts_with("sk-") || l.starts_with("eyj") || l.starts_with("bearer ")) {
        return t.size() >= 12;
    }
    // A long opaque run: 40+ characters of token alphabet, with letters and digits, no space or path separator.
    std::size_t run = 0;
    bool letters = false;
    bool digits = false;
    for (const char c : t) {
        const auto u = static_cast<unsigned char>(c);
        if (std::isalnum(u) != 0 || c == '_' || c == '-' || c == '.' || c == '+' || c == '=') {
            ++run;
            letters |= std::isalpha(u) != 0;
            digits |= std::isdigit(u) != 0;
            if (run >= 40 && letters && digits) return true;
        } else {
            run = 0;
            letters = digits = false;
        }
    }
    return false;
}

bool validAccountId(std::string_view id) {
    if (!id.starts_with("acc-") || id.size() < 5 || id.size() > 36) return false;
    return std::all_of(id.begin() + 4, id.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    });
}

Result<std::string> validateLabel(std::string_view label, const ClaudeSettings& settings, std::string_view exceptId) {
    const std::string t = trim(label);
    if (t.empty()) return fail("Give the account a name, such as Personal or Studio.");
    if (t.size() > 48) return fail("Keep the name to 48 characters.");
    if (looksLikeCredential(t)) return fail("That looks like a key or token. Use a plain name: Studio never stores one.");
    for (const AccountRecord& a : settings.accounts) {
        if (a.id != exceptId && lower(a.label) == lower(t)) {
            return fail("Another account is already called {}.", a.label);
        }
    }
    return t;
}

const AccountRecord* ClaudeSettings::find(std::string_view id) const {
    for (const AccountRecord& a : accounts) {
        if (a.id == id) return &a;
    }
    return nullptr;
}

bool validModelName(std::string_view model) {
    if (model.empty() || model.size() > 64 || model.front() == '-') return false; // never a flag
    return std::all_of(model.begin(), model.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '.' || c == '_' || c == ':' || c == '-' ||
               c == '[' || c == ']';
    });
}

bool validFolderEntry(std::string_view entry) {
    if (entry.empty() || entry.size() > 1024) return false;
    if (!(entry == "~" || entry.starts_with("~/") || entry.front() == '/')) return false;
    return std::none_of(entry.begin(), entry.end(), [](char c) {
        const auto u = static_cast<unsigned char>(c);
        return u < 0x20 || u == 0x7f;
    });
}

bool validEffort(std::string_view effort) {
    return std::find(kAgentEfforts.begin(), kAgentEfforts.end(), effort) != kAgentEfforts.end();
}

namespace {

json choiceJson(const AgentChoice& c) { return json{{"enabled", c.enabled}, {"model", c.model}, {"effort", c.effort}}; }

// A row that is missing or unusable keeps `into`'s default; a model or effort that is not usable is dropped, not passed on.
void readChoice(const json& agents, const char* key, AgentChoice& into) {
    const auto row = agents.find(key);
    if (row == agents.end() || !row->is_object()) return;
    if (const auto v = row->find("enabled"); v != row->end() && v->is_boolean()) into.enabled = v->get<bool>();
    if (const auto v = row->find("model"); v != row->end() && v->is_string()) {
        if (validModelName(v->get<std::string>())) {
            into.model = v->get<std::string>();
        } else {
            log::warn("settings: the {} agent's model name is not usable and was dropped", key);
        }
    }
    if (const auto v = row->find("effort"); v != row->end() && v->is_string()) {
        if (validEffort(v->get<std::string>())) {
            into.effort = v->get<std::string>();
        } else {
            log::warn("settings: the {} agent's effort is not one of the levels and was dropped", key);
        }
    }
}

} // namespace

json ClaudeSettings::toJson() const {
    json list = json::array();
    for (const AccountRecord& a : accounts) {
        list.push_back(json{{"id", a.id}, {"label", a.label}});
    }
    return json{{"executable", executable},
                {"activeAccount", activeAccount},
                {"accounts", std::move(list)},
                {"model", model},
                {"effort", effort},
                {"agents", json{{"engine", choiceJson(agents.engine)},
                                {"art", choiceJson(agents.art)},
                                {"reviewer", choiceJson(agents.reviewer)},
                                {"atOnce", agents.atOnce},
                                {"blender", agents.blender},
                                {"blenderMcp", agents.blenderMcp},
                                {"houdini", agents.houdini},
                                {"designer", agents.designer},
                                {"painter", agents.painter},
                                {"materialLibrary", agents.materialLibrary},
                                {"filmReader", agents.filmReader},
                                {"filmReaderAgreed", agents.filmReaderAgreed},
                                {"painterVramMb", agents.painterVramMb}}},
                {"readableFolders", readableFolders}};
}

Result<ClaudeSettings> ClaudeSettings::fromJson(const json& doc) {
    if (!doc.is_object()) return fail("settings 'claude' must be an object");
    if (auto r = checkNoCredential(doc, "claude"); !r) return std::unexpected(r.error());
    ClaudeSettings out;
    if (const auto it = doc.find("executable"); it != doc.end() && it->is_string()) out.executable = it->get<std::string>();
    if (const auto it = doc.find("accounts"); it != doc.end() && it->is_array()) {
        for (const json& row : *it) {
            if (!row.is_object()) continue;
            AccountRecord a{row.value("id", std::string{}), trim(row.value("label", std::string{}))};
            if (!validAccountId(a.id) || out.find(a.id) != nullptr) {
                log::warn("settings: a Claude account row with an unusable id was dropped");
                continue;
            }
            if (a.label.empty()) a.label = "Account";
            out.accounts.push_back(std::move(a));
        }
    }
    if (const auto it = doc.find("activeAccount"); it != doc.end() && it->is_string()) {
        const std::string id = it->get<std::string>();
        if (out.find(id) != nullptr) out.activeAccount = id;
    }
    // U-20: the assistant's model, effort and caps (clamped, as the old assistant settings were).
    if (const auto it = doc.find("model"); it != doc.end() && it->is_string()) out.model = it->get<std::string>();
    if (const auto it = doc.find("effort"); it != doc.end() && it->is_string()) out.effort = it->get<std::string>();
    // ADR-2419 and ADR-2451: the agents' switches, models and effort, how many run at once, and the art agent's Blender
    // paths (absolute, or empty for "find it").
    if (const auto it = doc.find("agents"); it != doc.end() && it->is_object()) {
        readChoice(*it, "engine", out.agents.engine);
        readChoice(*it, "art", out.agents.art);
        readChoice(*it, "reviewer", out.agents.reviewer); // ADR-3371: on when an older file does not name it
        if (const auto n = it->find("atOnce"); n != it->end() && n->is_number_integer()) {
            out.agents.atOnce = std::clamp(n->get<int>(), kAgentsAtOnceMin, kAgentsAtOnceMax);
        }
        if (const auto n = it->find("painterVramMb"); n != it->end() && n->is_number_integer()) {
            out.agents.painterVramMb = std::clamp(n->get<int>(), 512, 65536);
        }
        if (const auto n = it->find("filmReaderAgreed"); n != it->end() && n->is_boolean()) {
            out.agents.filmReaderAgreed = n->get<bool>();
        }
        for (auto [key, field] : {std::pair{"blender", &out.agents.blender}, std::pair{"blenderMcp", &out.agents.blenderMcp},
                                  std::pair{"houdini", &out.agents.houdini},
                                  std::pair{"designer", &out.agents.designer},
                                  std::pair{"painter", &out.agents.painter},
                                  std::pair{"materialLibrary", &out.agents.materialLibrary},
                                  std::pair{"filmReader", &out.agents.filmReader}}) {
            if (const auto v = it->find(key); v != it->end() && v->is_string()) {
                const std::string path = v->get<std::string>();
                if (path.empty() || path.front() == '/') {
                    *field = path;
                } else {
                    log::warn("settings: the art agent's '{}' path is not absolute and was dropped", key);
                }
            }
        }
    }
    // ADR-3085: the folders the assistant may read. Absent: the default (~/Documents/AV Gen). Present, even empty: as written,
    // each entry once, and only entries of the right shape (whether one may be read is decided at each launch).
    if (const auto it = doc.find("readableFolders"); it != doc.end() && it->is_array()) {
        out.readableFolders.clear();
        for (const json& v : *it) {
            if (!v.is_string() || !validFolderEntry(v.get<std::string>())) {
                log::warn("settings: a readable folder that is not a full path (or ~/...) was dropped");
                continue;
            }
            const std::string e = v.get<std::string>();
            if (std::find(out.readableFolders.begin(), out.readableFolders.end(), e) == out.readableFolders.end() &&
                out.readableFolders.size() < kReadableFoldersMax) {
                out.readableFolders.push_back(e);
            }
        }
    }
    // ADR-2652: an older file's "limits" (the removed run caps) is ignored.
    return out;
}

// ---- folders ---------------------------------------------------------------------------------------------------------

fs::path claudeRoot(const fs::path& prefsDir) { return prefsDir / "claude"; }
fs::path accountsRoot(const fs::path& prefsDir) { return claudeRoot(prefsDir) / "accounts"; }
fs::path accountDir(const fs::path& prefsDir, std::string_view id) { return accountsRoot(prefsDir) / std::string(id); }
fs::path transcriptsDir(const fs::path& prefsDir) { return claudeRoot(prefsDir) / "transcripts"; }
fs::path noAccountDir(const fs::path& prefsDir) { return claudeRoot(prefsDir) / "no-account"; }

// ---- the binary ------------------------------------------------------------------------------------------------------

BinaryLocation locateClaude(std::string_view configured, std::string_view pathEnv, const fs::path& home) {
    BinaryLocation out;
    if (const std::string c = trim(configured); !c.empty()) {
        out.configured = true;
        if (isExecutableFile(c)) {
            out.path = c;
        } else {
            out.problem = "The Claude Code path in Settings is not an executable file.";
        }
        return out;
    }
    std::size_t start = 0;
    while (start <= pathEnv.size()) {
        const std::size_t colon = pathEnv.find(':', start);
        const std::string_view dir =
            pathEnv.substr(start, colon == std::string_view::npos ? std::string_view::npos : colon - start);
        if (!dir.empty() && dir.front() == '/') {
            const fs::path candidate = fs::path(std::string(dir)) / "claude";
            if (isExecutableFile(candidate)) {
                out.path = candidate;
                return out;
            }
        }
        if (colon == std::string_view::npos) break;
        start = colon + 1;
    }
    if (!home.empty()) {
        const fs::path native = home / ".local" / "bin" / "claude";
        if (isExecutableFile(native)) out.path = native;
    }
    return out;
}

std::string parseVersion(std::string_view text) {
    const std::string t = trim(text);
    std::size_t i = 0;
    while (i < t.size() && (std::isdigit(static_cast<unsigned char>(t[i])) != 0 || t[i] == '.')) ++i;
    std::string v = t.substr(0, i);
    while (!v.empty() && v.back() == '.') v.pop_back();
    return v.find('.') == std::string::npos ? std::string{} : v;
}

int compareVersions(std::string_view a, std::string_view b) {
    auto parts = [](std::string_view v) {
        std::vector<long> out;
        std::size_t start = 0;
        while (start <= v.size()) {
            const std::size_t dot = v.find('.', start);
            const std::string_view p = v.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start);
            out.push_back(std::strtol(std::string(p).c_str(), nullptr, 10));
            if (dot == std::string_view::npos) break;
            start = dot + 1;
        }
        return out;
    };
    const auto pa = parts(a);
    const auto pb = parts(b);
    for (std::size_t i = 0; i < std::max(pa.size(), pb.size()); ++i) {
        const long x = i < pa.size() ? pa[i] : 0;
        const long y = i < pb.size() ? pb[i] : 0;
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

// ---- the launch ------------------------------------------------------------------------------------------------------

Result<Launch> makeLaunch(const fs::path& executable, const fs::path& configDir, const std::vector<std::string>& args,
                          const std::vector<std::string>& baseEnv) {
    if (executable.empty()) return fail("Claude Code is not installed");
    auto env = ai::claude_env::accountEnvironment(configDir, baseEnv); // the one scrub (ai/claude_env)
    if (!env) return std::unexpected(env.error());
    Launch l;
    l.executable = executable;
    l.configDir = configDir;
    l.argv.push_back(executable.string());
    l.argv.insert(l.argv.end(), args.begin(), args.end());
    l.env = std::move(*env);
    return l;
}

// ---- state -----------------------------------------------------------------------------------------------------------

const char* accountStateText(AccountState s) {
    switch (s) {
    case AccountState::Unknown: return "Not checked";
    case AccountState::Checking: return "Checking...";
    case AccountState::SignedIn: return "Signed in";
    case AccountState::SignedOut: return "Not signed in";
    case AccountState::Expired: return "Sign-in expired";
    case AccountState::SigningIn: return "Signing in...";
    case AccountState::SigningOut: return "Signing out...";
    case AccountState::Removing: return "Removing...";
    case AccountState::Error: return "Problem";
    }
    return "Not checked";
}

AccountStatus parseAuthStatus(std::string_view output, int exitCode, std::chrono::system_clock::time_point now) {
    AccountStatus s;
    // The JSON object is the output's first '{' to its last '}': a warning line before it is not an error.
    const std::size_t open = output.find('{');
    const std::size_t close = output.rfind('}');
    json doc = open != std::string_view::npos && close != std::string_view::npos && close > open
                   ? json::parse(output.substr(open, close - open + 1), nullptr, false)
                   : json();
    if (!doc.is_object()) {
        s.state = AccountState::Error;
        const std::string line = safeLastLine(std::string(output));
        s.detail = exitCode == 0 ? "Claude Code's sign-in status could not be read."
                                 : fmt::format("Claude Code could not report its sign-in status (exit {}){}{}", exitCode,
                                               line.empty() ? "." : ": ", line);
        return s;
    }
    s.email = doc.value("email", std::string{});
    if (s.email.empty()) {
        if (const auto acct = doc.find("account"); acct != doc.end() && acct->is_object()) {
            s.email = acct->value("email", std::string{});
        }
    }
    s.organisation = organisationOf(doc);
    s.authMethod = doc.value("authMethod", std::string{});
    if (const auto it = doc.find("loginExpiresAt"); it != doc.end()) {
        s.loginExpiresAt = parseExpiry(*it);
    }
    const bool loggedIn = doc.value("loggedIn", false);
    if (s.loginExpiresAt && *s.loginExpiresAt <= now) {
        s.state = AccountState::Expired;
    } else {
        s.state = loggedIn ? AccountState::SignedIn : AccountState::SignedOut;
    }
    // Studio's accounts are Claude subscription logins. A folder that reports something else (an API key the
    // environment scrub missed, a Console login) is said plainly rather than shown as signed in.
    if (s.state == AccountState::SignedIn && (lower(s.authMethod).find("api") != std::string::npos ||
                                              lower(s.authMethod).find("console") != std::string::npos)) {
        s.detail = "Signed in with " + s.authMethod + ", not a Claude subscription.";
    }
    return s;
}

std::string expiryText(const AccountStatus& status) {
    if (!status.loginExpiresAt) return {};
    const std::time_t t = std::chrono::system_clock::to_time_t(*status.loginExpiresAt);
    std::tm tm{};
    ::localtime_r(&t, &tm);
    char buf[64];
    std::strftime(buf, sizeof(buf), "%e %b %Y", &tm);
    const std::string date = trim(buf);
    return status.state == AccountState::Expired ? "Expired " + date : "Sign in again by " + date;
}

// ---- Child -----------------------------------------------------------------------------------------------------------

Child::Child(Child&& other) noexcept
    : pid_(std::exchange(other.pid_, -1)), fd_(std::exchange(other.fd_, -1)), exited_(other.exited_),
      exitCode_(other.exitCode_), output_(std::move(other.output_)) {}

Child& Child::operator=(Child&& other) noexcept {
    if (this != &other) {
        close();
        pid_ = std::exchange(other.pid_, -1);
        fd_ = std::exchange(other.fd_, -1);
        exited_ = other.exited_;
        exitCode_ = other.exitCode_;
        output_ = std::move(other.output_);
    }
    return *this;
}

Child::~Child() { close(); }

void Child::close() {
    if (running()) terminate();
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

Result<Child> Child::start(const Launch& launch) {
    int fds[2];
    if (::pipe(fds) != 0) return fail("cannot create a pipe for Claude Code: {}", std::strerror(errno));
    ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    ::fcntl(fds[0], F_SETFL, ::fcntl(fds[0], F_GETFL) | O_NONBLOCK);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, fds[1], STDERR_FILENO);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP); // its own group, so Cancel ends what it started too
    posix_spawnattr_setpgroup(&attr, 0);

    std::vector<char*> argv;
    for (const std::string& a : launch.argv) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    std::vector<char*> envp;
    for (const std::string& e : launch.env) envp.push_back(const_cast<char*>(e.c_str()));
    envp.push_back(nullptr);

    pid_t pid = -1;
    const int rc = ::posix_spawn(&pid, launch.executable.c_str(), &actions, &attr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    ::close(fds[1]);
    if (rc != 0) {
        ::close(fds[0]);
        return fail("cannot start Claude Code ({}): {}", launch.executable.string(), std::strerror(rc));
    }
    Child c;
    c.pid_ = pid;
    c.fd_ = fds[0];
    return c;
}

bool Child::poll() {
    if (pid_ <= 0) return true;
    if (fd_ >= 0) {
        char buf[4096];
        for (;;) {
            const ssize_t n = ::read(fd_, buf, sizeof(buf));
            if (n > 0) {
                if (output_.size() < 64 * 1024) output_.append(buf, static_cast<std::size_t>(n));
                continue;
            }
            if (n == 0) {
                ::close(fd_);
                fd_ = -1;
            }
            break; // EAGAIN: nothing more this frame
        }
    }
    if (!exited_) {
        int status = 0;
        const pid_t r = ::waitpid(pid_, &status, WNOHANG);
        if (r == pid_) {
            exited_ = true;
            exitCode_ = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
        } else if (r < 0 && errno == ECHILD) {
            exited_ = true;
        }
    }
    // Done when it has exited and the pipe is drained (a grandchild holding the pipe open does not keep it waiting).
    if (exited_ && fd_ >= 0) {
        char buf[4096];
        ssize_t n = 0;
        while ((n = ::read(fd_, buf, sizeof(buf))) > 0) {
            if (output_.size() < 64 * 1024) output_.append(buf, static_cast<std::size_t>(n));
        }
        ::close(fd_);
        fd_ = -1;
    }
    return exited_;
}

void Child::terminate() {
    if (pid_ <= 0 || exited_) return;
    ::kill(-pid_, SIGTERM);
    for (int i = 0; i < 50 && !poll(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!exited_) {
        ::kill(-pid_, SIGKILL);
        int status = 0;
        while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
        }
        exited_ = true;
        exitCode_ = 128 + SIGKILL;
    }
}

// ---- ClaudeAccounts --------------------------------------------------------------------------------------------------

ClaudeAccounts::ClaudeAccounts(fs::path prefsDir, ClaudeSettings& settings, std::vector<std::string> environment,
                               fs::path home)
    : prefsDir_(std::move(prefsDir)), settings_(settings), environment_(std::move(environment)), home_(std::move(home)) {}

ClaudeAccounts::~ClaudeAccounts() {
    for (Running& r : running_) r.child.terminate();
}

std::string ClaudeAccounts::labelOf(std::string_view id) const {
    const AccountRecord* a = settings_.find(id);
    return a != nullptr ? a->label : std::string("The account");
}

bool ClaudeAccounts::opRunning(std::string_view id) const {
    return std::any_of(running_.begin(), running_.end(), [&](const Running& r) { return r.op != Op::Version && r.id == id; });
}

bool ClaudeAccounts::busy() const { return !running_.empty(); }

AccountStatus ClaudeAccounts::status(std::string_view id) const {
    if (const auto it = status_.find(id); it != status_.end()) return it->second;
    return {};
}

Result<Launch> ClaudeAccounts::launchFor(std::string_view id, std::vector<std::string> args) const {
    if (prefsDir_.empty()) return fail("this session has no preferences folder, so it has no Claude accounts");
    const fs::path dir = id.empty() ? noAccountDir(prefsDir_) : accountDir(prefsDir_, id);
    return makeLaunch(binary_.location.path, dir, args, environment_);
}

Result<void> ClaudeAccounts::startOp(Op op, std::string_view id, std::vector<std::string> args, bool removeAfter,
                                     bool force) {
    auto launch = launchFor(id, std::move(args));
    if (!launch) return std::unexpected(launch.error());
    std::error_code ec;
    fs::create_directories(launch->configDir, ec);
    fs::permissions(launch->configDir, fs::perms::owner_all, fs::perm_options::replace, ec);
    auto child = Child::start(*launch);
    if (!child) return std::unexpected(child.error());
    running_.push_back(Running{op, std::string(id), std::move(*child), removeAfter, force, false, false});
    return {};
}

void ClaudeAccounts::refresh() {
    binary_ = BinaryInfo{};
    std::string path;
    for (const std::string& e : environment_) {
        if (e.starts_with("PATH=")) path = e.substr(5);
    }
    binary_.location = locateClaude(settings_.executable, path, home_);
    if (!binary_.installed()) {
        for (const AccountRecord& a : settings_.accounts) {
            status_[a.id] = AccountStatus{};
        }
        return;
    }
    if (startOp(Op::Version, {}, {"--version"})) binary_.checking = true;
    checkAll();
}

void ClaudeAccounts::checkStatus(std::string_view id) {
    if (settings_.find(id) == nullptr || opRunning(id)) return;
    if (!binary_.installed()) {
        status_[std::string(id)] = AccountStatus{};
        return;
    }
    AccountStatus& s = status_[std::string(id)];
    if (auto r = startOp(Op::Status, id, {"auth", "status", "--json"}); !r) {
        s.state = AccountState::Error;
        s.detail = r.error().message;
        return;
    }
    s.state = AccountState::Checking;
    s.detail.clear();
}

void ClaudeAccounts::checkAll() {
    for (const AccountRecord& a : settings_.accounts) checkStatus(a.id);
}

Result<std::string> ClaudeAccounts::add(std::string_view label) {
    if (prefsDir_.empty()) return fail("This session has no preferences folder, so it cannot keep accounts.");
    auto name = validateLabel(label, settings_);
    if (!name) return std::unexpected(name.error());
    std::random_device rd;
    std::string id;
    do {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "acc-%08x", static_cast<unsigned>(rd()));
        id = buf;
    } while (settings_.find(id) != nullptr || fs::exists(accountDir(prefsDir_, id)));

    std::error_code ec;
    const fs::path dir = accountDir(prefsDir_, id);
    fs::create_directories(dir, ec);
    if (ec) return fail("cannot create the account's folder: {}", ec.message());
    fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace, ec);
    fs::permissions(accountsRoot(prefsDir_), fs::perms::owner_all, fs::perm_options::replace, ec);
    // Option (b): every account's `projects` is the one shared transcript store, so a conversation continues on
    // whichever account is active (C0.3 resumes by absolute path; the link decides where a new session lands).
    fs::create_directories(transcriptsDir(prefsDir_), ec);
    fs::permissions(transcriptsDir(prefsDir_), fs::perms::owner_all, fs::perm_options::replace, ec);
    fs::create_directory_symlink(fs::path("..") / ".." / "transcripts", dir / "projects", ec);
    if (ec) log::warn("claude accounts: could not link the account's projects to the shared store: {}", ec.message());

    settings_.accounts.push_back(AccountRecord{id, *name});
    if (settings_.activeAccount.empty()) settings_.activeAccount = id;
    AccountStatus s;
    s.state = binary_.installed() ? AccountState::SignedOut : AccountState::Unknown; // a new folder has no login
    status_[id] = s;
    changed_ = true;
    message_ = *name + " added.";
    return id;
}

Result<void> ClaudeAccounts::rename(std::string_view id, std::string_view label) {
    auto it = std::find_if(settings_.accounts.begin(), settings_.accounts.end(), [&](const AccountRecord& a) { return a.id == id; });
    if (it == settings_.accounts.end()) return fail("no such account");
    auto name = validateLabel(label, settings_, id);
    if (!name) return std::unexpected(name.error());
    if (it->label != *name) {
        it->label = *name;
        changed_ = true;
    }
    return {};
}

Result<void> ClaudeAccounts::setActive(std::string_view id) {
    if (!id.empty() && settings_.find(id) == nullptr) return fail("no such account");
    if (settings_.activeAccount != id) {
        settings_.activeAccount = std::string(id);
        changed_ = true;
    }
    return {};
}

Result<void> ClaudeAccounts::signIn(std::string_view id) {
    if (settings_.find(id) == nullptr) return fail("no such account");
    if (!binary_.installed()) return fail("Claude Code is not installed.");
    if (opRunning(id)) return fail("{} is busy; try again in a moment.", labelOf(id));
    if (auto r = startOp(Op::Login, id, {"auth", "login"}); !r) return r;
    AccountStatus& s = status_[std::string(id)];
    s.state = AccountState::SigningIn;
    s.detail.clear();
    message_.clear();
    return {};
}

void ClaudeAccounts::cancelSignIn(std::string_view id) {
    for (Running& r : running_) {
        if (r.op == Op::Login && r.id == id) {
            r.cancelled = true;
            r.child.terminate();
        }
    }
}

void ClaudeAccounts::stopQuietly(std::string_view id) {
    for (Running& r : running_) {
        if (r.id == id && (r.op == Op::Login || r.op == Op::Status)) {
            r.cancelled = true;
            r.quiet = true;
            r.child.terminate();
        }
    }
    pump(std::chrono::system_clock::now());
}

Result<void> ClaudeAccounts::signOut(std::string_view id) {
    if (settings_.find(id) == nullptr) return fail("no such account");
    if (!binary_.installed()) return fail("Claude Code is not installed.");
    if (opRunning(id)) return fail("{} is busy; try again in a moment.", labelOf(id));
    if (auto r = startOp(Op::Logout, id, {"auth", "logout"}); !r) return r;
    status_[std::string(id)].state = AccountState::SigningOut;
    return {};
}

Result<void> ClaudeAccounts::remove(std::string_view id, bool force) {
    if (settings_.find(id) == nullptr) return fail("no such account");
    stopQuietly(id); // a sign-in or a check in progress ends here; a sign-out in progress is waited for
    if (opRunning(id)) return fail("{} is busy; try again in a moment.", labelOf(id));
    std::error_code ec;
    const bool hasFolder = fs::exists(accountDir(prefsDir_, id), ec);
    if (!hasFolder) {
        eraseAccount(id);
        return {};
    }
    if (!binary_.installed()) {
        if (!force) {
            return fail("Claude Code is not installed, so {} cannot be signed out first.", labelOf(id));
        }
        message_ = labelOf(id) + " removed without signing out: its sign-in may remain where Claude Code kept it.";
        eraseAccount(id);
        return {};
    }
    if (auto r = startOp(Op::Logout, id, {"auth", "logout"}, true, force); !r) return r;
    status_[std::string(id)].state = AccountState::Removing;
    return {};
}

bool ClaudeAccounts::eraseAccount(std::string_view id) {
    if (!validAccountId(id)) return false; // never a path from a string Studio did not make
    const fs::path dir = accountDir(prefsDir_, id);
    std::error_code ec;
    if (dir.parent_path() == accountsRoot(prefsDir_)) {
        fs::remove_all(dir, ec); // does not follow `projects`: the shared transcripts stay
        if (ec) {
            status_[std::string(id)] = AccountStatus{AccountState::Error, {}, {}, {}, {},
                                                     "The account's folder could not be deleted: " + ec.message()};
            return false;
        }
    }
    std::erase_if(settings_.accounts, [&](const AccountRecord& a) { return a.id == id; });
    if (settings_.activeAccount == id) {
        settings_.activeAccount = settings_.accounts.empty() ? std::string{} : settings_.accounts.front().id;
    }
    status_.erase(std::string(id));
    changed_ = true;
    return true;
}

bool ClaudeAccounts::finish(Running& r, std::chrono::system_clock::time_point now) {
    const int code = r.child.exitCode();
    const std::string& out = r.child.output();
    if (r.op == Op::Version) {
        binary_.checking = false;
        binary_.version = parseVersion(out);
        return true;
    }
    if (r.quiet || settings_.find(r.id) == nullptr) return true; // stopped for a removal, or removed meanwhile
    AccountStatus& s = status_[r.id];
    const std::string label = labelOf(r.id);
    switch (r.op) {
    case Op::Status: s = parseAuthStatus(out, code, now); break;
    case Op::Login:
        if (r.cancelled) {
            message_ = "Sign-in for " + label + " cancelled.";
            s.state = AccountState::Unknown;
            checkStatus(r.id); // an earlier sign-in may still stand
        } else if (code == 0) {
            message_ = label + ": sign-in finished.";
            checkStatus(r.id);
        } else {
            const std::string line = safeLastLine(out);
            s.state = AccountState::Error;
            s.detail = fmt::format("Sign-in did not complete (exit {}){}{}", code, line.empty() ? "." : ": ", line);
        }
        break;
    case Op::Logout:
        if (code == 0 || r.force) {
            if (r.removeAfter) {
                const std::string msg = code == 0 ? label + " signed out and removed."
                                                  : label + " removed; signing out failed, so its sign-in may remain "
                                                            "where Claude Code kept it.";
                if (eraseAccount(r.id)) message_ = msg;
            } else {
                s = AccountStatus{};
                s.state = AccountState::SignedOut;
                message_ = label + " signed out.";
            }
        } else {
            const std::string line = safeLastLine(out);
            s.state = AccountState::Error;
            s.detail = fmt::format("Signing out failed (exit {}){}{}{}", code, line.empty() ? "." : ": ", line,
                                   r.removeAfter ? " The account was not removed." : "");
        }
        break;
    case Op::Version: break;
    }
    return true;
}

void ClaudeAccounts::pump(std::chrono::system_clock::time_point now) {
    // Finishing one op can start another (a check after a sign-in), so walk by index over a stable snapshot.
    std::vector<Running> done;
    for (auto it = running_.begin(); it != running_.end();) {
        if (it->child.poll()) {
            done.push_back(std::move(*it));
            it = running_.erase(it);
        } else {
            ++it;
        }
    }
    for (Running& r : done) finish(r, now);
}

bool ClaudeAccounts::poll(std::chrono::system_clock::time_point now) {
    pump(now);
    return std::exchange(changed_, false);
}

bool ClaudeAccounts::waitIdle(std::chrono::milliseconds timeout) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (true) {
        pump(std::chrono::system_clock::now());
        if (running_.empty()) return true;
        if (std::chrono::steady_clock::now() >= end) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

} // namespace avgen::app::claude
