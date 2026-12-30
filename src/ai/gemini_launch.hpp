#pragma once

// How `agy` is started for a role of Studio's assistant (ADR-3400), and the only way it can be.
//
// `GeminiLaunch::prepare` writes one launch's files into a folder of its own, asks agy itself what it made of them, and
// gives back a launch only when the answer is exactly what was written. The command line lives inside that object, so there
// is no starting agy with other settings, without the hook or outside the sandbox.
//
//   <run>/work/                      agy's working folder; the project is not in it, and agy's files of the project are not read
//   <run>/work/.agents/              mcp_config.json (AV Gen's tools), hooks.json (the guard), agents/avgen.md (the role's text)
//   <run>/settings.json              the rules
//   <run>/guard.json  agy.sb         what the hook and the sandbox allow
//   <run>/tmp  log                   agy's temporary files and log
//
// The person's own `~/.gemini` is never written by Studio, and nothing of agy's is put into the project.

#include "ai/gemini_guard.hpp"
#include "core/error.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace avgen::ai {

inline constexpr const char* kGeminiAgent = "avgen"; // the role file's name, and what `init` must say

struct GeminiLaunchConfig {
    std::filesystem::path executable; // the person's `agy`
    std::filesystem::path home;       // the HOME it gets; its `.gemini` holds the sign-in
    std::filesystem::path runDir;     // an empty folder of this launch's own, 0700
    std::filesystem::path projectDir;
    std::vector<std::filesystem::path> readableFolders; // resolved and checked (file_access.hpp)
    std::vector<std::string> closed;                    // file_access.hpp's closed places
    std::string model;                                  // "gemini-...": nothing else is started
    std::string roleText;
    std::filesystem::path helper;                         // Studio's own executable: the relay and the hook
    std::vector<std::string> relayArguments{"mcp", "--attach"}; // the socket path is appended
    std::filesystem::path socket;                         // the attach endpoint's
    std::string ticket;
    std::vector<std::string> toolsOff;                    // tools of AV Gen's server agy must not offer
    std::string conversation;                             // continue this one; empty: a new one
    std::vector<std::pair<std::string, std::string>> extraEnvironment; // the test harness's
    std::chrono::milliseconds checkTimeout{15000};

    [[nodiscard]] Result<void> validate() const;
};

// What agy must report (gemini_check). Made from the very values that are written.
struct GeminiExpected {
    std::vector<std::string> allow;
    std::vector<std::string> deny;
    std::string hookCommand;
    std::filesystem::path hooksFile;
    std::filesystem::path work;
    std::string model;
};

// The answers agy gives, without a model, to `-p "/permissions"`, `/config` and `/hooks` with `--output-format json`, and
// its stream's `init` line, held to `expected`. "" when they are what they must be; otherwise what is wrong, for the log. An
// answer of another shape than the known one is wrong too: a setting nobody has read could be one that opens something.
[[nodiscard]] std::string checkGeminiPermissions(const nlohmann::json& answer, const GeminiExpected& expected);
[[nodiscard]] std::string checkGeminiConfig(const nlohmann::json& answer, const GeminiExpected& expected);
[[nodiscard]] std::string checkGeminiHooks(const nlohmann::json& answer, const GeminiExpected& expected);
[[nodiscard]] std::string checkGeminiInit(const nlohmann::json& line, const GeminiExpected& expected);

// The words a person sees when the check did not pass.
inline constexpr const char* kGeminiRefused =
    "Gemini was not started: this version of Antigravity CLI could not be confirmed to keep AV Gen's limits.";

class GeminiLaunch {
public:
    [[nodiscard]] static Result<GeminiLaunch> prepare(GeminiLaunchConfig config);

    struct Child {
        int pid = -1;
        int in = -1;  // its stdin
        int out = -1; // its stdout
        int err = -1; // its stderr
    };
    // Starts it, in a process group of its own. Refused when a file of the launch is no longer what was checked.
    [[nodiscard]] Result<Child> start() const;

    // The first line of its stream, once it comes: "" when it is the launch that was checked.
    [[nodiscard]] std::string checkInit(const nlohmann::json& line) const { return checkGeminiInit(line, expected_); }

    [[nodiscard]] const GeminiExpected& expected() const { return expected_; }
    [[nodiscard]] const std::vector<std::string>& argv() const { return argv_; } // to look at
    [[nodiscard]] bool resumes() const { return resumes_; }

private:
    GeminiLaunch() = default;
    [[nodiscard]] Result<nlohmann::json> ask(const std::string& question, std::chrono::milliseconds limit) const;

    std::filesystem::path work_;
    std::vector<std::string> asking_; // the command line up to what tells a question from a conversation
    std::vector<std::string> argv_;
    std::vector<std::string> environment_;
    std::vector<std::pair<std::filesystem::path, std::string>> files_; // as written
    GeminiExpected expected_;
    bool resumes_ = false;
};

} // namespace avgen::ai
