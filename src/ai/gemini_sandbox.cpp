#include "ai/gemini_sandbox.hpp"

#include "ai/file_access.hpp"
#include "ai/run_processes.hpp"
#include "take/take_audio.hpp"

#include <fmt/format.h>

#include <algorithm>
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

    std::string out = "(version 1)\n"
                      ";; AV Gen, for one run of agy (ADR-3400). Written by Studio; never edited by hand. The last rule that fits wins.\n"
                      "(allow default)\n";
    out += ";; Reads.\n";
    // Not the person's home folder only: other accounts, other disks and the folders every account shares hold files too.
    out += "(deny file-read-data" + subpath(p.home) + subpath(p.temp) +
           " (subpath \"/Users\") (subpath \"/Volumes\") (subpath \"/private/tmp\") (subpath \"/private/var/tmp\"))\n";
    out += "(allow file-read* file-read-data" + literal(p.home) + subpath(agy) + subpath(p.run) + literal(p.executable) + subpath(program);
    for (const fs::path& f : folders) {
        out += subpath(f);
    }
    out += ")\n";
    out += ";; Writes.\n(deny file-write*)\n";
    out += "(allow file-write*" + subpath(agy) + subpath(p.run / "work") + subpath(p.run / "tmp") + subpath(p.run / "log") +
           subpath(p.cache) + " (literal \"/dev/null\") (literal \"/dev/zero\") (literal \"/dev/dtracehelper\") (literal \"/dev/tty\"))\n";
    out += ";; What Studio wrote for this run stays as it wrote it, and stays where it is.\n";
    out += "(deny file-write*" + literal(p.run / "work") + subpath(p.run / "work" / ".agents") + literal(p.run / "tmp") +
           literal(p.run / "log") + ")\n";
    out += ";; The person's own agy customisations are not for this run, and it does not change them.\n";
    std::string own;
    for (const char* name : {"rules", "plugins", "skills", "agents", "workflows"}) {
        own += subpath(agy / "config" / name) + subpath(agy / "antigravity-cli" / name);
    }
    own += subpath(p.home / ".agents");
    own += fmt::format(" (regex #\"^{}/(config/|antigravity-cli/)?(mcp_config|hooks|rules|plugins|skills|agents)[.]json$\")", escaped(agy.string()));
    own += fmt::format(" (regex #\"^{}/(config/|antigravity-cli/)?(GEMINI|AGENTS)[.]md$\")", escaped(agy.string()));
    out += "(deny file-read-data file-write*" + own + ")\n";
    out += "(deny file-write*" + literal(agy) + literal(agy / "antigravity-cli" / "settings.json") + literal(agy / "settings.json") + ")\n";
    out += ";; Programs, and nothing that would run outside this sandbox.\n";
    out += "(deny process-exec*)\n";
    out += "(allow process-exec*" + literal(p.executable) + literal(p.helper) +
           " (literal \"/bin/sh\") (literal \"/bin/bash\") (literal \"/usr/bin/security\"))\n";
    out += "(deny lsopen)\n(deny job-creation)\n(deny appleevent-send)\n";
    out += "(deny signal)\n(allow signal (target self) (target same-sandbox))\n";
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
    out += "(allow file-read* file-read-data" + literal(p.home / "Library" / "Keychains" / "login.keychain-db") + ")\n";
    out += ";; A recording's audio, wherever it is; nor another name for it, nor a copy of its folder.\n";
    out += fmt::format("(deny file-read-data file-link file-write* (regex #\"{}\"))\n", take::kTakeAudioSandboxRegex);
    out += fmt::format("(deny file-clone (regex #\"{}\")", take::kTakeFolderSandboxRegex);
    for (const fs::path& f : folders) {
        out += literal(f);
    }
    out += ")\n";
    if (!sandbox.mark.empty()) {
        out += runMarkRule(sandbox.mark);
    }
    return out;
}

} // namespace avgen::ai
