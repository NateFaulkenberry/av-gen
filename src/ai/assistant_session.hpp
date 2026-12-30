#pragma once

// One conversation with the assistant of one project, whoever makes the model (ADR-3400): what the control plane asks of it.
// `ClaudeSession` runs the person's Claude Code. What comes back is a stream of `StreamEvent`s, in Claude Code's terms.
//
// Threads: as ClaudeSession says. One owner thread sends and stops; one consumer takes the events.

#include "ai/claude_stream.hpp"
#include "core/error.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

namespace avgen::ai {

struct AssistantEvent {
    enum class Kind : std::uint8_t { Stream, Exited };
    Kind kind = Kind::Stream;
    StreamEvent stream;
    int exitStatus = 0; // Exited: the wait status's exit code, or 128 + signal
    std::uint64_t child = 0; // which launch it came from (1, 2, ...)
};

class AssistantSession {
public:
    virtual ~AssistantSession() = default;

    // The account it runs on, for the journal and the limits; never a credential.
    [[nodiscard]] virtual const std::string& account() const = 0;

    // The conversation the next launch continues (an empty id: a new one). Not while running.
    virtual void setConversation(std::string id, bool existing = false) = 0;
    [[nodiscard]] virtual const std::string& conversation() const = 0;
    virtual void markEstablished() = 0;
    [[nodiscard]] virtual bool established() const = 0;
    // The next launch cannot continue the conversation: its record is gone.
    [[nodiscard]] virtual bool transcriptLost() const = 0;

    // A message; starts the child first when none runs.
    [[nodiscard]] virtual Result<void> send(const std::string& text, const std::string& uuid) = 0;
    // Another one for the running child, without waiting. False when it cannot take one.
    [[nodiscard]] virtual bool sendMore(const std::string& text, const std::string& uuid) = 0;
    virtual void flushInput() = 0;
    [[nodiscard]] virtual bool hasUnwritten() const = 0;

    [[nodiscard]] virtual std::optional<AssistantEvent> nextEvent(std::chrono::milliseconds wait) = 0;
    virtual void discardEvents() = 0;

    [[nodiscard]] virtual bool running() const = 0;
    [[nodiscard]] virtual std::uint64_t launches() const = 0;
    // The last launch continued a conversation rather than starting one.
    [[nodiscard]] virtual bool lastLaunchResumed() const = 0;
    [[nodiscard]] virtual std::chrono::steady_clock::time_point lastActivity() const = 0;

    // Ends the running turn.
    virtual void interrupt() = 0;
    // Closes the child's input: it finishes and exits. The next `send` continues the conversation.
    virtual void closeInput() = 0;
    virtual void closeInputThenEnd(std::chrono::milliseconds grace) = 0;
    virtual void stop() = 0;

    // The last few kilobytes the child wrote to stderr.
    [[nodiscard]] virtual std::string stderrTail() const = 0;
};

} // namespace avgen::ai
