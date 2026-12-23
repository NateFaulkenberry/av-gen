#pragma once

// When a request is finished, and what became of each message in it (ADR-3272).
//
// The orchestrator's agents work in the background, so one request is many turns: the person's words start one, a
// message sent meanwhile is read in the running turn or starts the next, and each agent that ends brings its report into a
// turn. A `result` therefore ends a turn, never the request. The request is finished when no turn runs, no agent works, no
// report is still to be read, no message is unread, and Claude Code says it is idle.
//
// This class holds those facts and nothing else: the control plane feeds it every line of the stream and asks. It is told
// the time, so a test can.
//
// What it relies on. A turn begins with its `init` line, before the model has said anything, and ends with its `result`. A
// message was read when its replayed line comes or a reply names it. An older Claude Code that names no messages: a turn's
// `result` answers the oldest one. One that never says "idle": the request ends as soon as nothing is outstanding. Lines
// that never come do not hold a request for ever: `Quiet` says when to stop waiting for them.
//
// No thread, no process, no clock of its own.

#include "ai/claude_stream.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace avgen::ai {

class RequestFlow {
public:
    using Clock = std::chrono::steady_clock;

    enum class Status : std::uint8_t {
        Turn,     // the orchestrator answers or works (a slow model is here, for as long as it takes)
        Agents,   // no turn; at least one agent works
        Settling, // neither, but something is still to come: a message or a report not read yet, or the word "idle"
        Quiet,    // Settling, and nothing has come for so long that nothing will
        Finished,
    };

    // Nothing but the word "idle", or a report or an agent's end that Claude Code, being idle, is done with, is missing.
    static constexpr std::chrono::seconds kIdleWait{10};
    // A message or a report is missing. An agent's notice is followed by its turn in well under a second.
    static constexpr std::chrono::minutes kReadWait{3};
    // The same, when this Claude Code names no messages, so nothing better than silence can be had.
    static constexpr std::chrono::seconds kUnnamedWait{10};
    // An agent the orchestrator's turn waited for (it is not in the background), missing after the turn has ended.
    static constexpr std::chrono::seconds kBlockingWait{10};

    // A message was written to the child.
    void sent(std::string uuid, Clock::time_point now);
    // Every line of the stream, in order.
    void observe(const StreamEvent& event, Clock::time_point now);

    [[nodiscard]] Status status(Clock::time_point now) const;
    [[nodiscard]] bool turnOpen() const { return turnOpen_; }
    // Agents at work, and their reports not read yet.
    [[nodiscard]] std::size_t outstanding() const { return runs_.size() + owed_.size(); }
    // Messages written and not known to be read, in the order written.
    [[nodiscard]] const std::vector<std::string>& unread() const { return unread_; }
    // The child's input was closed: silence counts from now.
    void waitAgain(Clock::time_point now) { lastLine_ = now; }
    // The child ended by itself after its input was closed: it answers everything it was given before it does.
    void allRead();

    // What the lines since the last call said about messages.
    struct News {
        std::vector<std::string> delivered;
        std::vector<std::string> read;
    };
    [[nodiscard]] News takeNews();

private:
    struct Run {
        std::string toolUseId;
        std::string taskId;
        std::string runId;
        bool background = false;
        bool listed = false; // the list of running agents has named it (it may do so before the agent's own first line)
    };
    Run* runOf(const std::string& toolUseId, const std::string& taskId);
    void end(const Run* run, bool reports);
    void read(const std::string& uuid);

    bool turnOpen_ = false;
    bool began_ = false; // a turn was seen: until then the child is starting, however long that takes
    bool idle_ = false;
    bool saysState_ = false; // session_state_changed was seen
    bool namesMessages_ = false;
    std::vector<Run> runs_;
    std::vector<std::string> list_; // Claude Code's newest list of running agents
    std::vector<std::string> unread_;
    std::vector<std::string> owed_; // runs that ended whose report no turn has read
    std::size_t owedAtStart_ = 0;   // ... when the running turn began
    Clock::time_point lastLine_{};
    News news_;
};

} // namespace avgen::ai
