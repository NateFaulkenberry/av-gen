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

#include <array>
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace avgen::ai {

inline constexpr const char* kGeminiAgent = "avgen"; // the role file's name, and what `init` must say

// A code requirement (`man csreq`): Google's own Developer ID team.
inline constexpr const char* kGoogleSigned = "anchor apple generic and certificate leaf[subject.OU] = \"EQHXZ8M8AV\"";
// The versions whose every setting somebody has read.
inline constexpr std::array<const char*, 2> kGeminiCheckedVersions{"1.6.5", "1.6.6"};

struct GeminiLaunchConfig {
    std::filesystem::path executable; // the person's `agy`
    std::string signer = kGoogleSigned; // what its signature must satisfy, checked before anything is started
    bool claudeToo = false;             // Claude is set up here, so a refusal may say that it still works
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
    std::string server = "avgen"; // AV Gen's server in this run: each role's has its own, for agy keeps each one's tools in a folder
    std::string ticket;
    std::vector<std::string> toolsOff;                    // tools of AV Gen's server agy must not offer
    std::string conversation;                             // continue this one; empty: a new one
    std::vector<std::pair<std::string, std::string>> extraEnvironment; // the test harness's
    std::string mark; // names this launch's processes (run_processes.hpp); empty: a new one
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
// its stream's `init` line, held to `expected`. "" when they are what they must be; otherwise what is wrong: the names of what
// differs, never a value. An answer of another shape than the known one is wrong too.
//
// A setting nobody has read could be one that opens something, so a new one is wrong unless it is null, empty or off. One that
// only changes how agy looks in a Terminal may be gone. `noted` gets the names of both.
[[nodiscard]] std::string checkGeminiPermissions(const nlohmann::json& answer, const GeminiExpected& expected);
[[nodiscard]] std::string checkGeminiConfig(const nlohmann::json& answer, const GeminiExpected& expected, std::string* noted = nullptr);
[[nodiscard]] std::string checkGeminiHooks(const nlohmann::json& answer, const GeminiExpected& expected);
[[nodiscard]] std::string checkGeminiInit(const nlohmann::json& line, const GeminiExpected& expected);

// What a person reads when agy is not started. What differed goes to the log. `geminiSaid` ends each sentence.
inline constexpr const char* kGeminiRefused =
    "Gemini was not started. Antigravity CLI did not confirm the limits AV Gen set for it. Your chat is safe";
inline constexpr const char* kGeminiNoAnswer =
    "Gemini was not started. Antigravity CLI did not answer when AV Gen asked it about its limits. Nothing is wrong with your account";
// agy writes down each server's tools and gives the model their names. When it can't, it gives the model all of them in full
// with every step, which would use up an allowance fast.
inline constexpr const char* kGeminiNoToolFolder =
    "Gemini was not started. Antigravity CLI cannot write in its own folder (.gemini in your home folder), and without that it "
    "would use up your allowance fast. Nothing is wrong with your account";
inline constexpr const char* kGeminiNotGoogles =
    "Gemini was not started. The Antigravity CLI on this Mac is not signed by Google, so AV Gen does not run it. Delete it, then run "
    "avgen assistant in Terminal. Your chat is safe";
[[nodiscard]] std::string geminiSaid(std::string_view sentence, bool claudeToo);
// For a version that is not in `kGeminiCheckedVersions`.
[[nodiscard]] std::string geminiUnchecked(std::string_view version, bool claudeToo);

inline constexpr const char* kGeminiSignedOut =
    "Gemini was not started. Your Google sign-in is missing or has run out. Open Settings > Assistant, sign in, and send your message "
    "again.";

// `codesign`'s word on a program: whole, and satisfying `requirement`. A yes is kept for as long as the file stays the same.
[[nodiscard]] bool codeSatisfies(const std::filesystem::path& program, const std::string& requirement);
// The command that asks, for whoever waits in another way.
[[nodiscard]] std::vector<std::string> codesignCommand(const std::filesystem::path& program, const std::string& requirement);

// The ports of the proxies in this environment, each once.
[[nodiscard]] std::vector<int> proxyPorts(const std::vector<std::string>& environment);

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

    // `agy usage --json`, in the same sandbox: what is left of the person's allowance. No model runs.
    [[nodiscard]] Result<nlohmann::json> usage() const;
    // agy says that nobody is signed in (`login --status`). Its exit code only: what it prints names the account, and is dropped.
    [[nodiscard]] bool signedOut() const;
    // What a person reads when this agy did not report what was written: it asks its version.
    [[nodiscard]] std::string refusal() const;

    [[nodiscard]] const GeminiExpected& expected() const { return expected_; }
    [[nodiscard]] const std::string& mark() const { return mark_; }
    [[nodiscard]] const std::vector<std::string>& argv() const { return argv_; } // to look at
    [[nodiscard]] bool resumes() const { return resumes_; }

private:
    GeminiLaunch() = default;
    [[nodiscard]] Result<std::string> run(std::vector<std::string> argv, std::chrono::milliseconds limit, int* code = nullptr) const;
    [[nodiscard]] Result<nlohmann::json> ask(std::vector<std::string> argv, std::chrono::milliseconds limit, int* code = nullptr) const;

    std::filesystem::path work_;
    std::string mark_;
    std::vector<std::string> usage_;
    std::vector<std::string> status_;
    std::vector<std::string> version_;
    std::vector<std::string> asking_; // the command line up to what tells a question from a conversation
    std::vector<std::string> argv_;
    std::vector<std::string> environment_;
    std::vector<std::pair<std::filesystem::path, std::string>> files_; // as written
    GeminiExpected expected_;
    bool resumes_ = false;
    bool claudeToo_ = false;
};

} // namespace avgen::ai
