#pragma once

// The Create workspace's thread, header and limit banner, without a window (ADR-2360; C0.3; the create-layout design
// note, D8, sections 1 and 2).
//
// The THREAD is a conversation about results, oldest first: for each iteration, a section marker, the person's
// messages, the system cards (a kit error block for a failure; a muted centred line for a notice or a recovery), and
// the orchestrator's message. A message sent while it runs is where it was sent, with what became of it (ADR-3272); one
// Studio still holds follows at the end, marked waiting. Tool calls are not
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
#include "ui/workspace/create_decision_logic.hpp"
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
    Waiting,      // a message Studio holds: the running request takes none now
    Activity,     // one tool call of the running (or finished) iteration: a compact row, `title` and `text`
    Working,      // the live "Working" row at the end of a running iteration
    Decision,     // a closed decision: a compact row ("Discard your unsaved changes? You chose Cancel.")
    Held,         // a Held task's card (U-4): a decision with its options, or the show hold; `card` says which
    Delegation,   // ADR-2420: work handed to an agent, one folded row; `delegation` says everything it shows
};

// ADR-2420 (C2 plan 5.1): one delegation as a row. Folded by default; its steps, files and the agent's own words show when
// it is expanded (the view keeps which). Every value is copied from the control plane's list or the journal.
struct DelegationStep {
    std::string title;
    std::string target;
    bool running = false;
    bool failed = false;
    bool undone = false; // it changed the project and the iteration was rolled back
};
struct DelegationCard {
    std::string agent;       // "art", "engine"
    std::string chip;        // "ART", "ENGINE"
    std::string description; // what the orchestrator asked for
    // "working", "held", "done", "failed", "stopped", "rolledback": the dot's colour and the word.
    std::string state;
    std::string headline;    // "Working · blender run · 41 s", "Done · 38 s", "Held: decision"
    std::string stats;       // "3 calls · 2 files so far · 18k tokens"
    bool running = false;
    std::vector<DelegationStep> steps; // the newest `kVisibleSteps`
    std::size_t earlier = 0;           // steps folded into Details > Steps
    std::vector<std::string> produced; // files it made, project-relative
    std::string closing;               // the agent's own closing words
};

struct ThreadRow {
    ThreadRowKind kind = ThreadRowKind::Status;
    std::string key;       // stable: the view caches a row's height by it
    std::string iteration; // the iteration it belongs to ("" for none)
    int n = 0;             // that iteration's number
    std::string title;     // Section: its status; Error: its code ("Failed", a tool's name)
    std::string text;      // the body, verbatim
    bool folded = false;   // Error: a tool's failure, one line (its first line and the tool's name) that opens on a click
    std::string recovery;  // Error: what happened to the work ("Everything it changed was rolled back together.")
    std::string at;        // ISO-8601, shown relative
    std::string message;   // Person, sent while the iteration ran: its journal id
    std::string state;     // ... and, while it runs, what became of it: "Sending", "Delivered", "Read"
    std::size_t feedback = 0; // Person: notes on results sent with it (C1); 0 draws nothing
    std::vector<std::string> feedbackLines; // Person: those notes' words, in the order they were made
    // Person (ADR-3271): the drawings sent with it, and the pictures with the marks on them (project-relative, one per
    // picture drawn on).
    std::size_t drawings = 0;
    std::vector<std::string> feedbackImages;
    // Activity: where the call stands. `running` until its result; `failed` when the tool refused or errored; `undone`
    // when it changed the project and the iteration was rolled back (Stop, a failure).
    bool running = false;
    bool failed = false;
    bool undone = false;
    // Held: the card (its buttons are the plane's: answerDecision, resumeCurrentTask, stopCurrentTask).
    HeldCard card;
    // Delegation: the agent's row.
    DelegationCard delegation;
};

// Per-iteration notices the view adds this run (an account switch). Keyed by iteration id.
using ThreadNotices = std::map<std::string, std::vector<std::string>>;

// `accountLabel` turns an account id into the person's label ("" when unknown: the id is never shown).
struct ThreadInputs {
    const IterationLog* log = nullptr;
    const std::vector<std::string>* waiting = nullptr;
    const ThreadNotices* notices = nullptr;
    const std::vector<app::JournalNote>* notes = nullptr; // the notes sent with an iteration are listed under its message
    std::function<std::string(const std::string&)> accountLabel;
};
[[nodiscard]] std::vector<ThreadRow> buildThread(const ThreadInputs& in);

// ADR-3374: what `buildThread` is made from, as counters, so that equal stamps mean equal rows without looking.
struct ThreadStamp {
    std::uint64_t log = 0;     // `IterationLog::revision`
    std::uint64_t tasks = 0;   // `AgentTask::changes`
    std::uint64_t notes = 0;   // `NotesModel::revision`
    std::size_t notices = 0;   // lines of notices (they are only added, until the log itself changes)
    std::int64_t second = -1;  // `liveSecond`: a running row shows how long it has run
    friend bool operator==(const ThreadStamp&, const ThreadStamp&) = default;
};
// The rows, made again only when the stamp, the held messages or an account's label changed.
class ThreadCache {
public:
    const std::vector<ThreadRow>& get(const ThreadInputs& in, const ThreadStamp& stamp);
    [[nodiscard]] std::uint64_t builds() const { return builds_; } // a test counts them over unchanged frames

private:
    ThreadStamp stamp_;
    std::vector<std::string> waiting_;
    std::map<std::string, std::string> labels_; // the accounts asked about, and what each was called
    std::vector<ThreadRow> rows_;
    std::uint64_t builds_ = 0;
};

// What "Copy chat" (and an error's copied text) uses: one row's text (a Person, Orchestrator or Waiting message, an error's title and
// text, a status line), and the whole conversation as plain text with a speaker on each message and a heading per
// iteration. Both are verbatim: nothing is rewritten for the clipboard.
[[nodiscard]] bool rowCopyable(const ThreadRow& row);
[[nodiscard]] std::string rowText(const ThreadRow& row);
[[nodiscard]] std::string conversationText(const std::vector<ThreadRow>& rows);

// The live events of one iteration, from its task's own steps, in the order they happened (the orchestrator's text as
// its own message, one compact row per tool call, "Working" while it runs). `finalText` is the orchestrator's closing
// message, when the journal already holds it: when the last text block is equal to it, `*closingShown` is set and the
// caller leaves the journal's copy out (the block stands for it, where it was said). Empty for an iteration
// read from the journal (it has no task). More than `kVisibleSteps` consecutive calls show the newest ones and a line
// saying how many are folded into Details > Steps.
inline constexpr std::size_t kVisibleSteps = 6;
[[nodiscard]] std::vector<ThreadRow> liveRows(const Iteration& it, std::string_view finalText,
                                              bool* closingShown = nullptr);

// ADR-2420: the rows of an iteration read from the journal (it has no live task): one per delegation, with the agent's
// closing words from `messages`. Empty for a live iteration (`liveRows` places its delegations where they began).
[[nodiscard]] std::vector<ThreadRow> delegationRows(const Iteration& it, const std::vector<app::JournalMessage>& messages);

// The seconds a delegation has been working, "41 s" / "2 min 5 s".
[[nodiscard]] std::string durationText(double seconds);
// "18k tokens", "1.2k tokens", "340 tokens".
[[nodiscard]] std::string tokensText(std::uint64_t tokens);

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
    std::string agents;   // "Orchestrator working", "Art: blender run 41 s \xc2\xb7 Engine: waiting", "" when idle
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

// The height a row is laid out with before it is drawn this frame. A row measured at another width keeps its measured
// height until it is drawn again: falling back to the text estimate on every width change makes the list flicker between
// two layouts when the scrollbar's own appearance changes the width (an expanded row then draws over its neighbours).
// A row never measured gets the estimate.
[[nodiscard]] float rowLayoutHeight(bool measuredBefore, float measuredHeight, float estimate);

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
    // An error pause (ADR-3273) always shows its three choices; during a show only keeping what is on screen applies.
    bool resumeEnabled = true;
    bool undoEnabled = true;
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

// The thread follows its newest content like a chat app: while the view sits at the bottom (within a few points; `max` is
// what the person saw, before this frame's content grew), or when the person has just sent a message, it stays pinned
// there as rows appear, grow or are re-measured. Scrolled up to read, it is left alone.
[[nodiscard]] bool threadFollows(float scrollY, float scrollMax, bool justSent);

// The composer box's height: its text's `contentHeight` plus padding, but at least `minLines` lines and at most
// `maxFraction` of the panel (then the box scrolls inside). Never below the minimum, even in a tiny panel.
[[nodiscard]] float composerBoxHeight(float contentHeight, float lineHeight, float padY, float panelHeight,
                                      int minLines = 3, float maxFraction = 0.4f);

} // namespace avgen::ui::workspace
