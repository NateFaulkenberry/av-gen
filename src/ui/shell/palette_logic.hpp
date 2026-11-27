#pragma once

// Go to Anything (Cmd+K): what the palette lists for a query (ADR-2295; plan section 5.7, A4 section 4.6).
// ImGui-free; the drawing is in ui/shell/shell.cpp.
//
// Sources, by prefix:
//   (none)  commands (workspaces among them), then recent projects, then help topics
//   >       commands only
//   ?       help topics only
//   @ # /   scene nodes, assets and parameters: not in this build yet (they arrive with Inspect, Phase D); the
//           palette says so in one disabled row rather than showing nothing
// A disabled command is listed greyed, with its gate's reason: "not now, because..." is part of being findable.
// In Perform, only live-safe commands are listed, and nothing else.

#include "ui/session/gates.hpp"
#include "ui/shell/commands.hpp"

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace avgen::ui::shell {

enum class PaletteKind { Command, Recent, Help, NotYet };

struct PaletteItem {
    PaletteKind kind = PaletteKind::Command;
    std::string id;     // the command id, the recent file's path, or the help topic id
    std::string label;  // what the row says
    std::string detail; // the category, the folder, or the topic's summary
    std::string keys;   // the shortcut, for a command
    session::Gate gate; // Enabled unless a command is gated now
    int score = 0;
};

struct HelpTopic {
    std::string id;
    std::string title;
};

struct PaletteSources {
    const CommandRegistry* commands = nullptr;
    GateContext gates;
    std::vector<std::filesystem::path> recent;
    std::vector<HelpTopic> help;
    bool perform = false; // only live-safe commands
};

struct PaletteQuery {
    char prefix = '\0'; // '>', '?', '@', '#', '/' or none
    std::string text;
};
[[nodiscard]] PaletteQuery parsePaletteQuery(std::string_view raw);

// The rows for a query, best first, at most `limit`.
[[nodiscard]] std::vector<PaletteItem> paletteItems(std::string_view raw, const PaletteSources& sources,
                                                    std::size_t limit = 40);

// The same case-insensitive scoring the command search uses: prefix 300, word start 200, substring 120,
// subsequence 50, no match 0.
[[nodiscard]] int paletteScore(std::string_view haystack, std::string_view needle);

} // namespace avgen::ui::shell
