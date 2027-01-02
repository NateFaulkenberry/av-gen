#pragma once

// The Create workspace's Results region, without a window (ADR-2360; C0.3; the create-layout design note, D8).
//
// The results are the project's render outputs as `output.list` reports them (each one's manifest: the job, its kind,
// when it was made, its files), grouped by the iteration that made them, newest first, then "Other results". An
// output belongs to the iteration whose run it was made during: from the iteration's start to its outcome (or to the
// next iteration's start, or now while it runs). Nothing is computed about the output itself; the card shows the
// engine's facts and a thumbnail of the output's own PNG.
//
// ImGui-free: tests/unit/test_create_results_logic.cpp.

#include "app/workspace_journal.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::workspace {

class IterationLog;
struct ResultGroup;
using Note = app::JournalNote;

enum class ResultKind : std::uint8_t { Still, Clip };

struct ResultCard {
    std::string job;       // the engine's job id
    std::string title;     // the output's file stem (a capture) or its folder (a sequence)
    std::string author;    // "Orchestrator", "Art agent", "Engine agent" (the job's `provenance.actor`, ADR-2420); else the
                           // job feed's source ("You"); may be ""
    std::string actor;     // `provenance.actor.role` as the engine recorded it ("" when it recorded none)
    bool art = false;      // ADR-2420: an agent's own file (an art preview), not a render job
    // A reference picture kept in the project (references/web, references/boards): not a render and not the agent's own
    // work. `source` says where it came from: the host the image was fetched from, or "Board of 4" for a board.
    bool reference = false;
    std::string source;
    std::string sourceUrl; // the full address, for the viewer's caption and the tooltip ("" for a board)
    std::string at;        // when the job was made (ISO-8601)
    ResultKind kind = ResultKind::Still;
    std::string image;     // a PNG to show (the capture, or a sequence's first frame); "" for a video
    std::string imageHash; // its sha256 from the manifest ("" when not recorded)
    std::string video;     // a video file, for a clip rendered as one; for an image sequence, its first frame (`sequence`)
    bool sequence = false; // a clip rendered as numbered images: the viewer plays them like a video
    std::string manifest;
    bool current = false;  // made from the scene as it is now
    bool currentKnown = true; // false: `output.list` could not say (the scene was edited during a running show)
    bool present = true;   // its file is still on disk
    bool small = false;    // ADR-3385: `image` is the small copy the clean-up kept; the original is gone
    // ... and the files it stands in for, by which it is still named (the chat's links). Only on the card with the job's id.
    std::vector<std::string> originals;
    // ... of one marked moment of a clip, in milliseconds. A clip with more than one has a card for each: the first keeps
    // the job's id, the others carry it in `clipJob`.
    std::optional<std::int64_t> keptAt;
    std::string clipJob;
    std::size_t frames = 0;
    std::string iteration; // the iteration it belongs to ("" for Other results)
    int n = 0;
    // C1 (the result viewer): a review-set render says which moment it shows (its title is then the moment's name), and
    // `older` marks a result made from an earlier state of the scene than the one open now ("older version").
    std::string moment;
    double momentTime = 0.0;
    std::string tier;    // the tier it was rendered at (`provenance.render.tier`); "" when not recorded
    std::string history; // "play" or "seek" (`provenance.render.history`)
    bool older = false;
    // ADR-3448: whether it shows the scene as a full render does, as `output.list` says it (`final`, `previewReasons`).
    // None: not a render, or an older one whose record does not say.
    std::optional<bool> isFinal;
    std::vector<std::string> previewReasons;
    // `at` parsed once (by `groupResults`), so sorting never parses a date again. None: `at` did not parse.
    std::optional<std::chrono::system_clock::time_point> madeAt;
    [[nodiscard]] bool review() const { return !moment.empty(); }
};

// "Final", "Preview: lower quality, small picture", or "" when it is not known. `brief`, for a thumbnail: the first reason
// and how many more.
[[nodiscard]] std::string finalLabel(const ResultCard& card, bool brief = false);

// A result the review set attached to an iteration (a `review` journal record): the job's iteration and moment.
struct ResultAttachment {
    std::string iteration;
    std::string moment;
    double time = 0.0;
};

// The cards in an `output.list` result (`{"outputs": [...]}`), in its order (newest first). Tolerant: an entry with
// no job or no files is skipped.
[[nodiscard]] std::vector<ResultCard> parseOutputs(const nlohmann::json& result);

// Whether a note belongs on a card's picture: one made on this result, and on a kept moment of a clip only those made at it.
[[nodiscard]] bool noteOnCard(const Note& note, const ResultCard& card);
// The card that shows the picture a result note was made on: the note's own job, or the kept picture of its moment.
[[nodiscard]] std::string cardForNote(const Note& note, const std::vector<ResultGroup>& groups);

// ADR-2420: who a result says made it, from `provenance.actor.role`: "Orchestrator" (avgen, assistant), "Engine agent",
// "Art agent"; "" for the person or a role this build does not name (the job feed's source says more).
[[nodiscard]] std::string actorAuthor(std::string_view role);

// ADR-2420: the previews an agent made, as result cards. Each PNG a delegation `produced` under a `preview/` folder is a card
// authored "Art agent" (or the agent's own name) in the iteration that asked for it. `projectFolder` resolves the
// project-relative paths; `exists` says whether the file is still there.
[[nodiscard]] std::vector<ResultCard> agentPreviewCards(const IterationLog& log,
                                                        const std::filesystem::path& projectFolder,
                                                        const std::function<bool(const std::filesystem::path&)>& exists);

struct IterationWindow {
    std::string id;
    int n = 0;
    std::chrono::system_clock::time_point from;
    std::optional<std::chrono::system_clock::time_point> to; // none: still running
};
// Every iteration's window, oldest first. An iteration with no outcome ends where the next one starts.
[[nodiscard]] std::vector<IterationWindow> iterationWindows(const IterationLog& log);

// The reference pictures in the project's `references/web` (each fetched image, with its `.source.json` note) and
// `references/boards` (a board's picture, with its note), as result cards: one per picture, titled by its file stem, made
// at the note's `fetchedAt`, `source` the host it came from. The card's job is "ref:<path from the project>", so a note
// pinned on it stays with the file. `windows` puts each in the iteration it was fetched during (""/0 when none holds
// it). Pictures without a readable note are still cards (source ""). Tolerant: a note that does not parse is ignored.
[[nodiscard]] std::vector<ResultCard> referenceCards(const std::filesystem::path& projectFolder,
                                                     const std::vector<IterationWindow>& windows);

// When Create asks for the project's outputs again. A project opened, an iteration that started or ended, a job that
// finished and a clean-up that removed files ask in every workspace; the 15 s look for files made elsewhere only while Create is on screen. During a show
// nothing is asked: the audience's frames come first, and what came due meanwhile is asked once when the show ends.
class ResultsPoll {
public:
    struct Facts {
        std::uint64_t generation = 0; // the open project
        std::size_t iterations = 0;
        std::size_t outcomes = 0;
        std::size_t unfinishedJobs = 0;
        std::uint64_t cleanups = 0;   // clean-ups that removed files (ADR-3385)
        bool known = false;   // an answer for this project is in
        bool visible = false; // the Create workspace is the one on screen
        bool show = false;    // a show is running, or Perform is on
    };
    static constexpr std::chrono::seconds kEvery{15};
    // True: ask now (counted as asked). Call every frame no answer is awaited.
    [[nodiscard]] bool due(const Facts& f, std::chrono::steady_clock::time_point now);

private:
    Facts asked_{};
    bool wanted_ = false;
    std::chrono::steady_clock::time_point at_{};
};

enum class ResultFilter : std::uint8_t { Everything, Stills, Clips, ThisIteration };
[[nodiscard]] const char* filterLabel(ResultFilter f);
// "everything", "stills", "clips", "iteration" (the capture flag's names).
[[nodiscard]] std::optional<ResultFilter> filterFromName(std::string_view name);

struct ResultGroup {
    std::string title;     // "Iteration 3", "Other results"
    std::string iteration; // "" for Other results
    int n = 0;
    std::vector<ResultCard> cards; // newest first
};

// `sources` maps a job id to who started it ("Assistant", "You"), from the job feed; an iteration's
// cards say "Orchestrator". Groups with no cards after the filter are left out. ThisIteration keeps only the newest
// iteration's group. `attached` (job id to attachment) puts a review render in the iteration that asked for it, whenever
// it finished, and orders those by their moment's time after the iteration's other results. `agentCards` (ADR-2420) join
// their iteration's group; one whose iteration has no window is left out.
[[nodiscard]] std::vector<ResultGroup> groupResults(std::vector<ResultCard> cards,
                                                    const std::vector<IterationWindow>& windows, ResultFilter filter,
                                                    const std::map<std::string, std::string>& sources = {},
                                                    const std::map<std::string, ResultAttachment>& attached = {},
                                                    const std::vector<ResultCard>& agentCards = {});

// The groups for the Results region, kept between frames. The region asks every frame; the groups are made again
// only when something they are made from changed: the outputs (`outputsRevision`), the filter, the iterations, who
// started which job, the review attachments, the agents' and references' cards, or the local calendar day.
class ResultGroupCache {
public:
    struct Inputs {
        std::uint64_t outputsRevision = 0;
        ResultFilter filter = ResultFilter::Everything;
        const std::vector<IterationWindow>* windows = nullptr;
        const std::map<std::string, std::string>* sources = nullptr;
        const std::map<std::string, ResultAttachment>* attached = nullptr;
        const std::vector<ResultCard>* agentCards = nullptr;
        std::chrono::system_clock::time_point now;
    };
    // `cards` makes the output cards, called only when the groups are made again.
    const std::vector<ResultGroup>& get(const Inputs& in, const std::function<std::vector<ResultCard>()>& cards);
    // How many times the groups were made (a test counts them over unchanged frames).
    [[nodiscard]] std::uint64_t regroups() const { return regroups_; }

private:
    std::string key_;
    std::vector<ResultGroup> groups_;
    bool have_ = false;
    std::uint64_t regroups_ = 0;
};

} // namespace avgen::ui::workspace
