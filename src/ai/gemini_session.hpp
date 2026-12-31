#pragma once

// One Gemini conversation for one project, on the person's own Antigravity CLI (ADR-3400).
//
// Every `agy` it starts comes from GeminiLaunch: in the sandbox, with AV Gen's rules and hook, and only when agy itself said
// that they are in force. The first line of each one's stream is held to the same launch before anything it says or asks for
// is taken.
//
// agy has no agents with limits of their own, so an agent is a second `agy`, started by `agent.start` (ai/agent_tools.hpp), with
// its own rules, its own folder and its own connection to the engine. The session answers those tools itself, and tells the
// rest of Studio about an agent in the words Claude Code uses (task_started, the running list, task_notification, and its
// report as a message), so the ledger, the request's flow and the views are the same for both assistants.
//
// No process outlives its use. An agent ends with its report, with agent.stop, and with the request's own process however
// that ended; every process of a launch carries the launch's mark and is looked for by it when the launch is over; and
// GeminiWatch does the same when Studio itself is gone.
//
// Threads: AssistantSession's. Each process has one thread that reads it, writes what did not fit its input and ends it.

#include "ai/agent_roles.hpp"
#include "ai/assistant_session.hpp"
#include "ai/delegation.hpp"
#include "ai/gemini_launch.hpp"
#include "ai/gemini_watch.hpp"
#include "api/attach_call.hpp"
#include "core/error.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace avgen::api {
class Session;
} // namespace avgen::api

namespace avgen::ai {

inline constexpr const char* kGeminiAccount = "gemini"; // agy has one sign-in, and Studio never learns whose
inline constexpr int kGeminiAgentsAtOnceMax = 3;

struct GeminiSessionConfig {
    std::filesystem::path executable; // the person's `agy`
    std::string signer = kGoogleSigned;
    bool claudeToo = false; // GeminiLaunchConfig's
    std::filesystem::path home;
    std::filesystem::path projectDir;
    std::string projectKey;
    std::vector<std::filesystem::path> readableFolders; // for the orchestrator and the engine agent
    std::vector<std::string> closed;
    std::filesystem::path skillsDir; // Studio's own skill files, for every role but the reviewer; empty: none
    std::string model;               // "gemini-helium-high"
    std::string roleText;
    std::vector<AgentRole> agents; // empty: it works alone. `model` is a whole model id
    int maxConcurrentAgents = 2;   // at most kGeminiAgentsAtOnceMax
    std::filesystem::path relayExecutable;
    std::vector<std::string> relayArguments{"mcp", "--attach"};
    std::filesystem::path runParentDir;    // for the attach endpoints (short, for AF_UNIX)
    std::filesystem::path runRoot;         // the launches' folders are made in it
    bool offerProjectLifecycle = false;
    std::function<bool(std::string_view role, std::string_view tool)> offered;
    std::shared_ptr<DelegationLedger> ledger;
    // What agy last said is left of the person's allowance. Any thread.
    std::function<void(const RateLimitInfo&)> onUsage;
    std::vector<std::pair<std::string, std::string>> extraEnvironment; // the test harness's
    std::chrono::milliseconds stopGrace{3000};
    std::chrono::milliseconds checkTimeout{12000};

    // The same launch as `other`'s: a running conversation need not be started again.
    [[nodiscard]] bool same(const GeminiSessionConfig& other) const;
};

// `agy usage --json`: the Gemini allowance with the least left. Empty when it cannot be read.
[[nodiscard]] std::optional<RateLimitInfo> geminiUsage(const nlohmann::json& answer);

// Why a turn failed, from the AGY_ERROR line agy writes to stderr.
[[nodiscard]] Interruption geminiFailure(std::string_view stderrText);

// Fresh tokens in a first step. The recorded ones took 2,900 to 8,600; every tool in full is about 65,000 more.
inline constexpr std::uint64_t kGeminiHeavyFirstStep = 30000;

class GeminiSession : public AssistantSession {
public:
    GeminiSession(api::Session& session, api::AttachCallHook hook, GeminiSessionConfig config);
    ~GeminiSession() override; // stop()
    GeminiSession(const GeminiSession&) = delete;
    GeminiSession& operator=(const GeminiSession&) = delete;

    [[nodiscard]] const GeminiSessionConfig& config() const { return config_; }
    [[nodiscard]] const std::string& account() const override { return account_; }

    void setConversation(std::string id, bool existing = false) override;
    [[nodiscard]] const std::string& conversation() const override { return conversation_; }
    void markEstablished() override;
    [[nodiscard]] bool established() const override { return established_; }
    [[nodiscard]] bool transcriptLost() const override { return false; } // only agy knows, and it says so when it is asked

    [[nodiscard]] Result<void> send(const std::string& text, const std::string& uuid) override;
    [[nodiscard]] bool sendMore(const std::string& text, const std::string& uuid) override;
    void flushInput() override {} // the process's own thread writes the rest
    [[nodiscard]] bool hasUnwritten() const override;

    [[nodiscard]] std::optional<AssistantEvent> nextEvent(std::chrono::milliseconds wait) override;
    void discardEvents() override;

    [[nodiscard]] bool running() const override;
    [[nodiscard]] std::uint64_t launches() const override { return launches_; }
    [[nodiscard]] bool lastLaunchResumed() const override { return resumed_; }
    [[nodiscard]] std::chrono::steady_clock::time_point lastActivity() const override;

    void interrupt() override;
    void closeInput() override;
    void closeInputThenEnd(std::chrono::milliseconds grace) override;
    void stop() override;

    [[nodiscard]] std::string stderrTail() const override;

    // Every process now running, by role (the tests).
    [[nodiscard]] std::vector<std::pair<std::string, int>> processes() const;

private:
    struct Process;
    [[nodiscard]] Result<void> begin(Process& p, const std::string& model, const std::string& roleText, const std::string& conversation,
                                     std::vector<std::filesystem::path> folders);
    [[nodiscard]] Result<void> claim();
    void saveMarks();
    void serve(Process& p, const std::function<void(std::string_view)>& line);
    void clean(Process& p);
    void readMain(Process& p, std::string_view line);
    void readAgent(Process& p, std::string_view line);
    void runAgent(const std::shared_ptr<Process>& p, const AgentRole& role, const api::AttachReply& reply);
    void onCall(Process& p, const api::AttachCall& call, api::AttachReply reply);
    void agentCall(const api::AttachCall& call, const api::AttachReply& reply);
    [[nodiscard]] bool write(Process& p, const std::string& text, const std::string& uuid);
    [[nodiscard]] Interruption whyFailed(Process& p);
    void askUsage(const Process& p, bool failed);
    void endAgents();
    void tell(StreamEvent event);         // to the ledger, then the queue
    void tellRunning();
    void push(AssistantEvent event);
    void reapMain();
    void joinAgents(bool all);

    api::Session* session_;
    api::AttachCallHook hook_;
    GeminiSessionConfig config_;
    std::string account_ = kGeminiAccount;
    std::string conversation_;
    bool established_ = false;
    bool resumed_ = false;
    std::atomic<std::uint64_t> launches_{0};
    std::filesystem::path folder_;   // this project's, in runRoot
    std::filesystem::path lockFile_;
    GeminiWatch watch_;

    mutable std::mutex mainMutex_; // main_, the pointer
    std::shared_ptr<Process> main_;
    std::thread usageThread_;
    std::chrono::steady_clock::time_point usageAsked_{};

    mutable std::mutex agentsMutex_; // agents_, accepting_, nextAgent_, marks_, reports_
    std::vector<std::shared_ptr<Process>> agents_;
    bool accepting_ = false;
    int nextAgent_ = 0;
    std::vector<std::string> marks_;
    std::map<std::string, std::string> reports_; // the message's id -> the agent's id

    mutable std::mutex mutex_; // events_, activity_, said_, lastError_
    std::condition_variable changed_;
    std::deque<AssistantEvent> events_;
    std::string said_; // the conversation agy named
    std::string lastError_;
    std::chrono::steady_clock::time_point activity_ = std::chrono::steady_clock::now();
};

} // namespace avgen::ai
