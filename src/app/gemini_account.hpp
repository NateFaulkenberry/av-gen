#pragma once

// Gemini in Studio's settings (ADR-3400): the choice of assistant, where the person's Antigravity CLI (`agy`) is and whether
// it is signed in, and what a person reads before anything goes to Google.
//
// The sign-in is agy's own. Studio asks `agy login --status` for its exit code and drops what it prints, which holds the
// person's address. "Sign in" opens Terminal with `agy login`, only when it is pressed. Nothing of agy's is started before
// `codesign` has said that it is Google's.
//
// agy writes files of its own when it is first started, and the sandbox Studio runs it in closes those places. So an agy that
// is signed in and has never run is started once without the sandbox, after the person agreed to what goes to Google: with
// `/config`, which reaches no model, in an empty folder. What it answers is dropped.

#include "ai/assistant_kind.hpp"
#include "ai/gemini_launch.hpp"
#include "app/claude_accounts.hpp"
#include "core/error.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace avgen::app::gemini {

inline constexpr const char* kMinimumVersion = "1.6.5";
inline constexpr const char* kTermsUrl = "https://antigravity.google/terms";

// ---- the settings section (`AppSettings::gemini`) ----------------------------------------------------------------------

struct GeminiSettings {
    std::string executable; // "" = find `agy`
    std::string model = "gemini-helium";
    std::string effort = "high";
    // Model "": the orchestrator's.
    claude::AgentChoice engine{true, "", "medium"};
    claude::AgentChoice art{true, "", "high"};
    claude::AgentChoice reviewer{true, "", "high"};
    int atOnce = claude::kAgentsAtOnceDefault;

    [[nodiscard]] nlohmann::json toJson() const;
    // A model or effort Studio does not offer, or a path that is not absolute, is the default.
    [[nodiscard]] static GeminiSettings fromJson(const nlohmann::json& doc);
    friend bool operator==(const GeminiSettings&, const GeminiSettings&) = default;
};

// ---- which assistant ---------------------------------------------------------------------------------------------------

// The word the installer saved in `<home>/.avgen-install/answers/assistant`: "claude", "gemini", "both", "none", or "" for
// anything else.
[[nodiscard]] std::string installerAnswer(const std::filesystem::path& home);
// For a person who has not chosen in Studio. Empty: ask them. Claude when nothing speaks for Gemini.
[[nodiscard]] std::optional<ai::AssistantKind> firstAssistant(std::string_view installer, bool claudeAccounts, bool agyFound);

// ---- what goes to Google -------------------------------------------------------------------------------------------------

inline constexpr const char* kNoticeTitle = "What Gemini can see and do inside AV Gen";
// (heading, words), in order.
[[nodiscard]] const std::vector<std::pair<std::string, std::string>>& noticeText();

// ---- agy -----------------------------------------------------------------------------------------------------------------

// The path in Settings, else `<home>/.local/bin/agy`, else `agy` on `pathEnv`.
[[nodiscard]] claude::BinaryLocation locateAgy(std::string_view configured, std::string_view pathEnv, const std::filesystem::path& home);

class GeminiAccount {
public:
    enum class SignIn : std::uint8_t { Unknown, Checking, SignedIn, SignedOut };
    enum class FirstRun : std::uint8_t { Unknown, Running, Done, Failed };

    // `folder`: where the file Terminal opens is written (`<prefs>/gemini`).
    GeminiAccount(std::filesystem::path folder, GeminiSettings& settings, std::string pathEnv, std::filesystem::path home,
                  std::vector<std::pair<std::string, std::string>> extraEnvironment = {}, std::string signer = ai::kGoogleSigned);
    GeminiAccount(const GeminiAccount&) = delete;
    GeminiAccount& operator=(const GeminiAccount&) = delete;
    ~GeminiAccount();

    // Made, it knows only where agy is: a person who uses Claude has nothing of it started.
    void refresh(); // finds agy again, and asks its version and sign-in
    [[nodiscard]] bool asked() const { return asked_; }
    void check();   // the sign-in only
    void poll(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()); // once a frame
    [[nodiscard]] bool busy() const { return signed_.running() || version_.running() || status_.running() || first_.running(); }

    // Opens Terminal with `agy login`, and looks every few seconds whether it is done.
    Result<void> signIn();
    std::function<bool(const std::filesystem::path& file)> openInTerminal; // the host's; unset: signIn fails
    // Whether Gemini is the assistant in use. Only then is an agy that never ran started once to set itself up: opening
    // its page of Settings while Claude is in use starts nothing of the kind. Unset: it is not.
    std::function<bool()> inUse;

    [[nodiscard]] const claude::BinaryInfo& binary() const { return binary_; }
    [[nodiscard]] SignIn state() const { return state_; }
    [[nodiscard]] FirstRun firstRun() const { return firstRun_; }
    [[nodiscard]] const char* stateText() const; // "Signed in", "Not signed in", "Not installed", "Update needed", ...
    // Why Gemini cannot work now, as a sentence ("" when it can, or when that is not known).
    [[nodiscard]] std::string problem() const;
    [[nodiscard]] GeminiSettings& settings() { return settings_; }
    [[nodiscard]] const GeminiSettings& settings() const { return settings_; }

private:
    enum class Signature : std::uint8_t { Unknown, Google, Other };
    [[nodiscard]] Result<claude::Child> run(std::vector<std::string> arguments) const;
    [[nodiscard]] Result<claude::Child> start(std::vector<std::string> command) const;
    void askAgy();
    void startFirstRun(std::chrono::steady_clock::time_point now);
    void endFirstRun(bool well);

    std::filesystem::path folder_;
    GeminiSettings& settings_;
    std::string pathEnv_;
    std::filesystem::path home_;
    std::vector<std::string> environment_;
    claude::BinaryInfo binary_;
    std::string signer_;
    Signature signature_ = Signature::Unknown;
    claude::Child signed_;
    claude::Child version_;
    claude::Child status_;
    claude::Child first_;
    FirstRun firstRun_ = FirstRun::Unknown;
    std::filesystem::path firstFolder_;
    std::chrono::steady_clock::time_point firstUntil_{};
    SignIn state_ = SignIn::Unknown;
    bool asked_ = false;
    std::chrono::steady_clock::time_point started_{};
    std::chrono::steady_clock::time_point watchUntil_{}; // a sign-in was started: ask again until then
    std::chrono::steady_clock::time_point askNext_{};
};

} // namespace avgen::app::gemini
