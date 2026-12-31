#include "ai/gemini_sandbox.hpp"

#include "ai/file_access.hpp"
#include "ai/run_processes.hpp"
#include "take/take_audio.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <string_view>
#include <system_error>

#include <limits.h>
#include <unistd.h>

namespace avgen::ai {
namespace fs = std::filesystem;

namespace {

bool quotable(const std::string& s) {
    return std::none_of(s.begin(), s.end(), [](char c) {
        const auto u = static_cast<unsigned char>(c);
        return c == '"' || c == '\\' || u < 0x20 || u == 0x7f;
    });
}

// The path the kernel matches: absolute, links followed, no trailing separator.
Result<fs::path> resolved(const fs::path& p, const char* what) {
    std::error_code ec;
    fs::path out = p.is_absolute() ? fs::weakly_canonical(p, ec) : fs::path{};
    if (out.has_relative_path() && out.filename().empty()) {
        out = out.parent_path();
    }
    if (ec || out.empty() || out == out.root_path() || !quotable(out.string())) {
        return fail("Gemini's sandbox: the {} path cannot be used", what); // the path itself is not repeated: it may be private
    }
    return out;
}

std::string subpath(const fs::path& p) { return fmt::format(" (subpath \"{}\")", p.string()); }
std::string literal(const fs::path& p) { return fmt::format(" (literal \"{}\")", p.string()); }

// A path inside a regular expression.
std::string escaped(const std::string& s) {
    std::string out;
    for (const char c : s) {
        if (std::string_view(".[]{}()*+?^$|").find(c) != std::string_view::npos) {
            out += '[';
            out += c;
            out += ']';
        } else {
            out += c;
        }
    }
    return out;
}

fs::path systemFolder(int name) {
    char buffer[PATH_MAX] = {};
    const std::size_t n = ::confstr(name, buffer, sizeof buffer);
    if (n == 0 || n > sizeof buffer) {
        return {};
    }
    std::error_code ec;
    fs::path out = fs::weakly_canonical(buffer, ec);
    if (!ec && out.has_relative_path() && out.filename().empty()) {
        out = out.parent_path();
    }
    return ec ? fs::path{} : out;
}

} // namespace

fs::path systemTempFolder() {
#ifdef __APPLE__
    return systemFolder(_CS_DARWIN_USER_TEMP_DIR);
#else
    return {};
#endif
}

fs::path systemCacheFolder() {
#ifdef __APPLE__
    return systemFolder(_CS_DARWIN_USER_CACHE_DIR);
#else
    return {};
#endif
}

Result<std::string> geminiSandboxProfile(const GeminiSandbox& sandbox) {
    struct {
        fs::path home, run, executable, helper, temp, cache;
    } p;
    struct {
        const fs::path* from;
        fs::path* to;
        const char* what;
    } const needed[] = {{&sandbox.home, &p.home, "home"},       {&sandbox.run, &p.run, "run folder's"},
                        {&sandbox.executable, &p.executable, "program's"}, {&sandbox.helper, &p.helper, "helper's"},
                        {&sandbox.temp, &p.temp, "temporary folder's"}, {&sandbox.cache, &p.cache, "cache folder's"}};
    for (const auto& n : needed) {
        auto r = resolved(*n.from, n.what);
        if (!r) {
            return std::unexpected(r.error());
        }
        *n.to = std::move(*r);
    }
    const fs::path agy = p.home / ".gemini";
    if (pathWithin(p.run, agy) || pathWithin(agy, p.run) || pathWithin(p.home, p.run) || pathWithin(p.temp, p.run)) {
        return fail("Gemini's sandbox: the run folder is in the wrong place");
    }
    // Studio's executable loads its libraries from beside it, or from its application bundle.
    fs::path program = p.helper.parent_path();
    if (program.filename() == "MacOS") {
        program = program.parent_path();
    }
    if (pathWithin(p.home, program) || pathWithin(agy, program)) {
        return fail("Gemini's sandbox: the helper is in the wrong place");
    }
    std::vector<fs::path> folders;
    for (const fs::path& f : sandbox.folders) {
        auto r = resolved(f, "folder's");
        if (!r) {
            return std::unexpected(r.error());
        }
        if (pathWithin(p.home, *r) || pathWithin(agy, *r) || pathWithin(*r, agy) || pathWithin(p.run, *r) || pathWithin(*r, p.run)) {
            return fail("Gemini's sandbox: a folder to read is too broad, or is agy's own");
        }
        folders.push_back(std::move(*r));
    }

    const auto socket = resolved(sandbox.socket, "socket's");
    if (!socket) {
        return std::unexpected(socket.error());
    }
    if (sandbox.server.empty() || !std::ranges::all_of(sandbox.server, [](unsigned char c) { return std::isalnum(c) != 0 || c == '-'; })) {
        return fail("Gemini's sandbox: the server's name cannot be used");
    }
    const fs::path cli = agy / "antigravity-cli";
    const fs::path signIn = p.home / "Library" / "Keychains" / "login.keychain-db";
    const std::string mds = subpath(p.cache / "mds"); // the keychain's program keeps its index there

    std::string out = "(version 1)\n"
                      ";; AV Gen, for one run of agy (ADR-3400). Written by Studio; never edited by hand. The last rule that fits wins.\n"
                      "(allow default)\n";
    // Where people's files are: this home folder, other accounts, other disks and the folders every program shares.
    const std::string personal = subpath(p.home) + subpath(p.temp) + subpath(p.cache) +
                                 " (subpath \"/Users\") (subpath \"/Volumes\") (subpath \"/private/tmp\") (subpath \"/private/var/tmp\")"
                                 " (subpath \"/private/var/folders\")";
    std::string mayRead = literal(p.home) + literal(agy) + subpath(cli) + literal(agy / "config") + literal(agy / "config" / "config.json") +
                          subpath(agy / "config" / "projects") + literal(agy / "antigravity-unified-session") + subpath(p.run) +
                          literal(p.executable) + subpath(program) + mds;
    for (const fs::path& f : folders) {
        mayRead += subpath(f);
    }
    out += ";; Reads.\n(deny file-read-data" + personal + ")\n";
    out += "(allow file-read* file-read-data" + mayRead + ")\n";

    out += ";; Writes: the run's own folders, and in agy's folder only what a run of it has been seen to write.\n(deny file-write*)\n";
    std::string mayWrite;
    for (const char* name : {"brain", "cache", "conversations", "crashes", "implicit", "log", "media_cas", "presence"}) {
        mayWrite += subpath(cli / name);
    }
    mayWrite += subpath(cli / "mcp" / sandbox.server);
    mayWrite += fmt::format(" (prefix \"{}\") (prefix \"{}\")", (cli / "cli.log").string(), (cli / "conversation_summaries.db").string());
    mayWrite += literal(agy / "antigravity-unified-session");
    out += "(allow file-write*" + mayWrite + subpath(p.run / "work") + subpath(p.run / "tmp") + subpath(p.run / "log") + mds +
           " (literal \"/dev/null\") (literal \"/dev/zero\") (literal \"/dev/dtracehelper\") (literal \"/dev/tty\"))\n";
    out += ";; No second name for a file, no copy that needs no reading, and no link but agy's own to its last log.\n";
    out += "(deny file-link file-clone)\n";
    out += fmt::format("(deny file-write-create (require-all (vnode-type SYMLINK) (require-not (prefix \"{}\"))))\n", (cli / "cli.log").string());
    out += ";; What Studio wrote for this run stays as it wrote it, and stays where it is.\n";
    out += "(deny file-write*" + literal(p.run / "work") + subpath(p.run / "work" / ".agents") + literal(p.run / "tmp") +
           literal(p.run / "log") + ")\n";
    out += ";; The person's own agy customisations are not for this run.\n";
    out += "(deny file-read-data file-write*" + subpath(p.home / ".agents");
    out += fmt::format(" (regex #\"^{}/(rules|plugins|skills|agents|workflows)(/|$)\")", escaped(cli.string()));
    out += fmt::format(" (regex #\"^{}/(mcp_config|hooks|rules|plugins|skills|agents|workflows)[.]json$\")", escaped(cli.string()));
    out += fmt::format(" (regex #\"^{}/(GEMINI|AGENTS)[.]md$\"))\n", escaped(cli.string()));

    out += ";; Programs, and nothing that would run outside this sandbox.\n";
    out += "(deny process-exec*)\n";
    out += "(allow process-exec*" + literal(p.executable) + literal(p.helper) +
           " (literal \"/bin/sh\") (literal \"/bin/bash\") (literal \"/usr/bin/security\"))\n";
    out += "(deny lsopen)\n(deny job-creation)\n(deny appleevent-send)\n";
    out += "(deny signal)\n(allow signal (target self) (target same-sandbox))\n";

    out += ";; Network: the web over https, names, and agy's own server on localhost, at a port it picks itself.\n";
    out += "(deny network*)\n";
    out += "(allow network-outbound (remote tcp \"*:443\") (remote udp \"*:443\") (remote tcp \"localhost:*\")"
           " (literal \"/private/var/run/mDNSResponder\") (control-name \"com.apple.netsrc\"))\n";
    for (const int port : sandbox.proxyPorts) {
        out += fmt::format("(allow network-outbound (remote tcp \"*:{}\"))\n", port);
    }
    out += "(allow network-bind (local tcp \"*:*\"))\n(allow network-inbound (local tcp \"localhost:*\"))\n";
    out += ";; What often listens on localhost and does what it is asked: debuggers, containers, notebooks, databases.\n(deny network-outbound";
    for (const int port : {22, 80, 1234, 2375, 2376, 3000, 3306, 4400, 5000, 5432, 5900, 6379, 8000, 8080, 8888, 9222, 9229, 11434, 27017}) {
        if (std::ranges::find(sandbox.proxyPorts, port) == sandbox.proxyPorts.end()) {
            out += fmt::format(" (remote tcp \"localhost:{}\")", port);
        }
    }
    out += ")\n";

    out += ";; Closed places, whatever is allowed above.\n";
    std::string closed = subpath("/Library/Keychains") + subpath(p.home / "Library" / "Keychains");
    for (const std::string& c : sandbox.closed) {
        if (!fs::path(c).is_absolute() || !quotable(c)) {
            return fail("Gemini's sandbox: a closed place cannot be written as a rule");
        }
        closed += c.ends_with('*') ? fmt::format(" (prefix \"{}\")", c.substr(0, c.size() - 1)) : subpath(fs::path(c));
    }
    out += "(deny file-read-data file-write*" + closed + ")\n";
    out += ";; agy's Google sign-in is in the login keychain: this one file, for reading.\n";
    out += "(allow file-read* file-read-data" + literal(signIn) + ")\n";
    out += ";; A recording's audio, wherever it is.\n";
    out += fmt::format("(deny file-read-data file-write* (regex #\"{}\"))\n", take::kTakeAudioSandboxRegex);

    // The rules above are for agy. Each other program gets only what it is there for, by the path of the program that asks.
    const auto of = [](const char* what, const std::string& program_, const std::string& target) {
        return fmt::format("(deny {} (require-all (process-path \"{}\"){}))\n", what, program_, target);
    };
    const auto but = [](const std::string& these) { return " (require-not (require-any" + these + "))"; };
    const std::string anyPersonal = " (require-any" + personal + ")";
    // By name: a rule for one operation counts for more than one for "network*", wherever it stands.
    constexpr const char* kNetwork = "network-outbound network-bind network-inbound";
    const std::string null = " (literal \"/dev/null\")";
    out += ";; The shell is there to start the hook: it reads and writes nothing of the person's, and starts nothing else.\n";
    for (const char* shell : {"/bin/sh", "/bin/bash"}) {
        out += of("process-exec*", shell, but(literal(p.helper) + " (literal \"/bin/bash\")"));
        out += of("file-read-data", shell, anyPersonal + but(subpath(program)));
        out += of("file-write*", shell, but(null));
        out += of(kNetwork, shell, "");
    }
    const std::string helper = p.helper.string();
    out += ";; Studio's program: the hook, which looks at the file agy asks for, and the relay, which has one socket.\n";
    out += of("process-exec*", helper, "");
    out += of("file-read-data", helper, " (require-any" + subpath(agy) + subpath(p.home / "Library" / "Keychains") + ")" +
                                            but(subpath(cli / "mcp" / sandbox.server) + subpath(cli / "brain")));
    out += of("file-write*", helper, but(null));
    out += of(kNetwork, helper, "");
    out += fmt::format("(allow network-outbound (require-all (process-path \"{}\") (literal \"{}\")))\n", helper, socket->string());
    out += ";; The keychain's program: that keychain.\n";
    out += of("process-exec*", "/usr/bin/security", "");
    out += of("file-read-data", "/usr/bin/security", anyPersonal + but(literal(signIn) + mds));
    out += of("file-write*", "/usr/bin/security", but(null + mds));
    out += of(kNetwork, "/usr/bin/security", "");
    if (!sandbox.mark.empty()) {
        out += runMarkRule(sandbox.mark);
    }
    return out;
}

} // namespace avgen::ai
