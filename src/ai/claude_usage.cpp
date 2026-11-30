#include "ai/claude_usage.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <fstream>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace avgen::ai {
namespace fs = std::filesystem;
using nlohmann::json;

bool credentialShapedKey(std::string key) {
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const char* word : {"token", "secret", "password", "credential", "apikey", "api_key", "oauth"}) {
        if (key.find(word) != std::string::npos) {
            return true;
        }
    }
    return key == "key" || key.ends_with("key");
}

namespace {

json withoutCredentials(const json& j) {
    if (j.is_object()) {
        json out = json::object();
        for (const auto& [k, v] : j.items()) {
            if (!credentialShapedKey(k)) {
                out[k] = withoutCredentials(v);
            }
        }
        return out;
    }
    if (j.is_array()) {
        json out = json::array();
        for (const json& v : j) {
            out.push_back(withoutCredentials(v));
        }
        return out;
    }
    return j;
}

bool carriesCredential(const json& j) {
    if (j.is_object()) {
        for (const auto& [k, v] : j.items()) {
            if (credentialShapedKey(k) || carriesCredential(v)) {
                return true;
            }
        }
    } else if (j.is_array()) {
        for (const json& v : j) {
            if (carriesCredential(v)) {
                return true;
            }
        }
    }
    return false;
}

bool safeComponent(const std::string& s) {
    return !s.empty() && s.size() <= 64 && s != "." && s != ".." &&
           std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_' || c == '.'; });
}

} // namespace

fs::path claudeUsagePath(const fs::path& usageDir, const std::string& account) {
    if (usageDir.empty() || !safeComponent(account)) {
        return {};
    }
    return usageDir / (account + ".json");
}

Result<void> writeClaudeUsage(const fs::path& usageDir, const ClaudeUsage& usage) {
    const fs::path file = claudeUsagePath(usageDir, usage.account);
    if (file.empty()) {
        return fail("claude usage: '{}' is not an account id", usage.account);
    }
    std::error_code ec;
    if (!fs::is_directory(usageDir, ec)) {
        fs::create_directories(usageDir, ec);
        if (ec) {
            return fail("claude usage: cannot make '{}': {}", usageDir.string(), ec.message());
        }
        ::chmod(usageDir.c_str(), 0700);
    }
    const json doc{{"account", usage.account},
                   {"seenAt", usage.seenAt},
                   {"rateLimitInfo", withoutCredentials(usage.info.raw.is_null() ? json::object() : usage.info.raw)}};
    const std::string text = doc.dump(2) + "\n";
    std::string tmp = (usageDir / ("." + usage.account + ".json.XXXXXX")).string();
    const int fd = ::mkstemp(tmp.data());
    if (fd < 0) {
        return fail("claude usage: cannot write in '{}': {}", usageDir.string(), std::strerror(errno));
    }
    (void)::fchmod(fd, 0600);
    std::size_t done = 0;
    bool ok = true;
    while (done < text.size()) {
        const ssize_t n = ::write(fd, text.data() + done, text.size() - done);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            ok = false;
            break;
        }
        done += static_cast<std::size_t>(n);
    }
    ok = ok && ::fsync(fd) == 0;
    ::close(fd);
    if (!ok || ::rename(tmp.c_str(), file.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return fail("claude usage: cannot write '{}'", file.string());
    }
    return {};
}

Result<ClaudeUsage> readClaudeUsage(const fs::path& usageDir, const std::string& account) {
    const fs::path file = claudeUsagePath(usageDir, account);
    if (file.empty()) {
        return fail("claude usage: '{}' is not an account id", account);
    }
    std::ifstream in(file);
    if (!in) {
        return fail("no usage seen yet for '{}'", account);
    }
    const json doc = json::parse(in, nullptr, false);
    if (!doc.is_object() || doc.value("account", std::string{}) != account) {
        return fail("claude usage: '{}' is not a usage file", file.string());
    }
    if (carriesCredential(doc)) {
        return fail("claude usage: '{}' carries a credential-shaped field and was not read", file.string());
    }
    // The same parser the stream uses, so the meter reads exactly what the plane saw.
    const StreamEvent e = parseStreamLine(json{{"type", "rate_limit_event"}, {"rate_limit_info", doc.value("rateLimitInfo", json::object())}}.dump());
    ClaudeUsage out;
    out.account = account;
    out.info = e.rateLimit;
    out.seenAt = doc.value("seenAt", std::string{});
    return out;
}

} // namespace avgen::ai
