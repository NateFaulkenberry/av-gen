#pragma once

// The last usage Claude Code reported for each account (U-20 follow-up; the Claude accounts plan, section 3, "Usage
// per account"): `<prefs>/claude/usage/<account id>.json`, written from each `rate_limit_event`, read by Studio's
// usage meter. The file holds `rate_limit_info` as Claude Code sent it and when it was seen. Never a credential: a
// credential-shaped field is dropped before it is written, and the reader refuses a file that carries one.
//
// Written atomically (a 0600 temporary file in the same folder, then renamed over the old one), so a reader never
// sees half a file.

#include "ai/claude_stream.hpp"
#include "core/error.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>

namespace avgen::ai {

struct ClaudeUsage {
    std::string account;
    RateLimitInfo info; // status, resetsAt, rateLimitType, utilization, raw
    std::string seenAt; // ISO-8601 UTC
};

// `<usageDir>/<account>.json`. Empty when the account id is not one safe path component.
[[nodiscard]] std::filesystem::path claudeUsagePath(const std::filesystem::path& usageDir, const std::string& account);
// Writes the account's usage file (making the folder, 0700, when missing).
[[nodiscard]] Result<void> writeClaudeUsage(const std::filesystem::path& usageDir, const ClaudeUsage& usage);
// Reads it back. A missing file is an error the caller can show as "no usage seen yet".
[[nodiscard]] Result<ClaudeUsage> readClaudeUsage(const std::filesystem::path& usageDir, const std::string& account);

// True for a JSON key that names a credential ("token", "secret", "password", "credential", "apiKey", "oauth", ...).
[[nodiscard]] bool credentialShapedKey(std::string key);

} // namespace avgen::ai
