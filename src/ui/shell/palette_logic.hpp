#pragma once

// Go to Anything (Cmd+K): what the palette lists for a query (ADR-2295; plan section 5.7, A4 section 4.6).
// ImGui-free; the drawing is in ui/shell/shell.cpp.
//
// Sources, by prefix:
//   (none)  commands (workspaces among them), then recent projects, then help topics
//   >       commands only
//   ?       help topics only
//   @       scene nodes (`scene.find_nodes`, debounced; ADR-2368): choosing one selects it and opens Inspect
//   #       the project's assets (`asset.list`, debounced): choosing one opens its detail in Inspect, never loads it
//   /       parameters: not in this build yet; the palette says so in one disabled row rather than showing nothing
//   The @ and # rows are found by Inspect (`PaletteFound`); with no finder (no project, no Inspect) they are the
//   same disabled "not in this build" row.
// A disabled command is listed greyed, with its gate's reason: "not now, because..." is part of being findable.
// In Perform, only live-safe commands are listed, and nothing else.

#include "ui/session/gates.hpp"
#include "ui/shell/commands.hpp"

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace avgen::ui::shell {

enum class PaletteKind { Command, Recent, Help, NotYet, Node, Asset, Info };

struct PaletteItem {
    PaletteKind kind = PaletteKind::Command;
    std::string id;     // the command id, the recent file's path, or the help topic id
    std::string label;  // what the row says
    std::string detail; // the category, the folder, or the topic's summary
    std::string keys;   // the shortcut, for a command
    std::string whyItStays; // G-2: for an Advanced panel, why it is still one (the row's tooltip)
    session::Gate gate; // Enabled unless a command is gated now
    int score = 0;
};

struct HelpTopic {
    std::string id;
    std::string title;
};

// What Inspect found for the current @ or # query (ADR-2368). `prefix` and `forText` say which query the rows answer:
// rows for an older text are still shown, marked as searching, until the new answer lands.
struct PaletteFound {
    bool available = false; // a finder is installed (a project is open)
    bool pending = false;
    char prefix = '\0';
    std::string forText;
    std::vector<PaletteItem> items; // kind Node or Asset
    std::size_t matched = 0;        // all matches (the rows are capped)
};

struct PaletteSources {
    const CommandRegistry* commands = nullptr;
    GateContext gates;
    std::vector<std::filesystem::path> recent;
    std::vector<HelpTopic> help;
    bool perform = false; // only live-safe commands
    PaletteFound found;   // @ nodes and # assets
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
