#pragma once

// Which assistant the person chose (ADR-3400), and what Studio calls its parts. Claude's words are the ones Studio has always
// used.

#include <cstdint>
#include <string_view>

namespace avgen::ai {

enum class AssistantKind : std::uint8_t { Claude, Gemini };

struct AssistantWords {
    const char* id;          // in the settings and the journal
    const char* name;        // "Claude"
    const char* program;     // what runs, in a sentence: "Claude Code stopped with an error"
    const char* account;     // "the Claude account"
    const char* limit;       // why a request waits
    const char* signIn;
    const char* settings;    // its page of Settings
};

[[nodiscard]] constexpr const AssistantWords& assistantWords(AssistantKind kind) {
    constexpr static AssistantWords kClaude{"claude", "Claude", "Claude Code", "the Claude account", "the Claude account reached its usage limit",
                                            "Claude Code is not signed in on this account", "Settings > Assistant"};
    constexpr static AssistantWords kGemini{"gemini", "Gemini", "Gemini", "your Google account", "your Google account reached its Gemini usage limit",
                                            "Antigravity CLI is not signed in", "Settings > Assistant"};
    return kind == AssistantKind::Gemini ? kGemini : kClaude;
}

[[nodiscard]] constexpr AssistantKind assistantKindOf(std::string_view id) {
    return id == assistantWords(AssistantKind::Gemini).id ? AssistantKind::Gemini : AssistantKind::Claude;
}

} // namespace avgen::ai
