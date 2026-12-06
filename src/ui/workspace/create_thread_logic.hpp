#pragma once

// The Create workspace's thread, header and limit banner, without a window (ADR-2360; C0.3; the create-layout design
// note, D8, sections 1 and 2).
//
// The THREAD is a conversation about results, oldest first: for each iteration, a section marker, the person's
// messages, the system cards (a kit error block for a failure; a muted centred line for a notice or a recovery), and
// the orchestrator's message. Messages typed while a turn runs follow at the end, marked waiting. Tool calls are not
// in the thread; they are Details > Steps.
//
// Every word on a row is copied: the person's and the orchestrator's from the journal's `message` records, a
// failure's from the outcome or the live task's step, a pause's from the control plane. The thread adds only its own
// labels ("Recovered.", "Paused: usage limit").
//
// The HEADER maps the newest iteration's state to a chip, an activity line and which buttons show (Approve and Reject
// only while a decision is pending). The LIMIT BANNER maps a pause to its choices.
//
// ImGui-free: tests/unit/test_create_thread_logic.cpp.

#include "app/workspace_journal.hpp"
#include "ui/workspace/create_claude.hpp"
#include "ui/workspace/create_logic.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::workspace {

// ---- time --------------------------------------------------------------------------------------------------------

// "2026-11-27T10:15:02Z" (fractions of a second and a numeric offset are read too). Nothing when it is not a time.
[[nodiscard]] std::optional<std::chrono::system_clock::time_point> parseIsoTime(std::string_view text);
// "just now", "4 min ago", "3 h ago", "yesterday", "5 days ago", then the date ("27 Nov 2026"). "" for no time.
[[nodiscard]] std::string relativeTime(std::string_view iso, std::chrono::system_clock::time_point now);

// ---- the thread --------------------------------------------------------------------------------------------------

enum class ThreadRowKind : std::uint8_t {
    Section,      // "Iteration 3" and its status
    Person,       // "You"
    Orchestrator, // "Orchestrator"
    Error,        // a kit error block: a failure
    Status,       // a muted centred line: a notice, a recovery, a pause
    Waiting,      // a message kept for the orchestrator's next turn
};

struct ThreadRow {
    ThreadRowKind kind = ThreadRowKind::Status;
    std::string key;       // stable: the view caches a row's height by it
    std::string iteration; // the iteration it belongs to ("" for none)
    int n = 0;             // that iteration's number
    std::string title;     // Section: its status; Error: its code ("Failed", a tool's name)
    std::string text;      // the body, verbatim
    std::string recovery;  // Error: what happened to the work ("Everything it changed was rolled back together.")
    std::string at;        // ISO-8601, shown relative
    std::size_t feedback = 0; // Person: notes on results sent with it (C1); 0 draws nothing
};

// Per-iteration notices the view adds this run (an account switch). Keyed by iteration id.
using ThreadNotices = std::map<std::string, std::vector<std::string>>;

// `accountLabel` turns an account id into the person's label ("" when unknown: the id is never shown).
struct ThreadInputs {
    const IterationLog* log = nullptr;
    const std::vector<std::string>* waiting = nullptr;
    const ThreadNotices* notices = nullptr;
    std::function<std::string(const std::string&)> accountLabel;
};
[[nodiscard]] std::vector<ThreadRow> buildThread(const ThreadInputs& in);

// What "Copy chat" (and an error's copied text) uses: one row's text (a Person, Orchestrator or Waiting message, an error's title and
// text, a status line), and the whole conversation as plain text with a speaker on each message and a heading per
// iteration. Both are verbatim: nothing is rewritten for the clipboard.
[[nodiscard]] bool rowCopyable(const ThreadRow& row);
[[nodiscard]] std::string rowText(const ThreadRow& row);
[[nodiscard]] std::string conversationText(const std::vector<ThreadRow>& rows);

// The system cards of one iteration, in order (the part of `buildThread` that reads the live task and the outcome).
[[nodiscard]] std::vector<ThreadRow> systemCards(const Iteration& it, const std::function<std::string(const std::string&)>& accountLabel);

// ---- the orchestrator's text: headings, lists and code only (no markdown engine) -----------------------------------

enum class TextBlockKind : std::uint8_t { Paragraph, Heading, Bullet, Code };
struct TextSpan {
    std::string text;
    bool code = false;   // `like this`
    bool strong = false; // **like this**
};
struct TextBlock {
    TextBlockKind kind = TextBlockKind::Paragraph;
    std::vector<TextSpan> spans; // Code: one span, the block's lines verbatim
};
[[nodiscard]] std::vector<TextBlock> parseBlocks(std::string_view text);
[[nodiscard]] std::vector<TextSpan> parseSpans(std::string_view line);
// The text a block's selectable field holds (and so what Cmd+C copies): its spans joined, markers gone. It is built
// once per frame from the row's text, so the same row gives the same bytes every frame and the selection holds.
[[nodiscard]] std::string blockPlainText(const TextBlock& block);

// ---- the header --------------------------------------------------------------------------------------------------

enum class ChipRole : std::uint8_t { Muted, Agent, Held, Waiting, Success, Error, Warning };

struct HeaderFacts {
    bool hasPlane = true;
    bool configured = false;
    std::string unconfiguredReason;
    bool projectOpen = false;
    const Iteration* newest = nullptr;
    std::optional<claude::Pause> pause; // the newest iteration's, when Paused
    std::function<std::string(const std::string&)> accountLabel;
};

struct HeaderState {
    std::string chip;     // "Iteration 3 · Working", "Paused: usage limit", "Ready"
    ChipRole role = ChipRole::Muted;
    std::string activity; // the orchestrator's current step, or what to do next
    std::string agents;   // "Orchestrator working", "" when idle
    bool decision = false; // Approve and Reject show
};
[[nodiscard]] HeaderState headerFor(const HeaderFacts& f);

// ---- the virtualised list ----------------------------------------------------------------------------------------

// Which rows of a list of `heights` (with `spacing` between rows) are inside [scrollY, scrollY + viewH).
struct RowWindow {
    std::size_t first = 0; // the first visible row
    std::size_t last = 0;  // one past the last visible row
    float top = 0.0f;      // where `first` starts
    float total = 0.0f;    // the whole list's height
};
[[nodiscard]] RowWindow visibleRows(const std::vector<float>& heights, float spacing, float scrollY, float viewH);

// ---- the limit banner (the Claude accounts plan, section 6) ----------------------------------------------------------

struct AccountChoice {
    std::string id;
    std::string label;
    bool signedIn = false;
    bool active = false;
};

struct LimitBanner {
    bool shown = false;
    std::string title;   // "Studio reached its weekly limit (resets Sun 03:00)."
    std::string detail;  // Claude Code's own words, and the cut-off calls
    std::vector<AccountChoice> switchTo; // other signed-in accounts: "Switch to <label> and resume"
    std::string switchReason;            // why there is no switch ("No other account is signed in")
    bool signIn = false;      // "Sign in again" (a sign-in pause)
    bool resume = false;      // "Resume" (after signing in again on the same account)
    bool stopKeep = false;    // "Stop and keep changes"
    bool stopUndo = false;    // "Stop and undo the iteration"
    bool stopOnly = false;    // during a show: only "Stop" (it keeps what is on screen)
};
// `reset` formats the reset time ("Sun 03:00"); empty: the banner says no time.
[[nodiscard]] LimitBanner limitBannerFor(const std::optional<claude::Pause>& pause,
                                         const std::vector<AccountChoice>& accounts, bool showActive,
                                         const std::function<std::string(double)>& reset);
// "weekly limit", "5-hour limit", "usage limit".
[[nodiscard]] std::string limitName(std::string_view rateLimitType);
// "Sun 03:00" in local time (or UTC), for a reset within the week; else "27 Nov 03:00".
[[nodiscard]] std::string resetText(double epochSeconds, std::chrono::system_clock::time_point now, bool utc = false);

} // namespace avgen::ui::workspace
