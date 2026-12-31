#pragma once

// ADR-3274: how a render pass is cut into bands of rows so no command buffer runs long, with no WebGPU in it, so the unit
// tests hold every rule. `gpu::WorkSlicer` (work_slicer.hpp) is the half that draws and measures.
//
// A pass's cost is learned under its label, from the frame's own GPU timestamps when it was drawn whole and from its
// bands when it was cut. A pass predicted cheap is drawn exactly as it always was: one pass, in the frame's buffer. A
// pass predicted dear is cut into bands whose predicted time is the target. A pass nobody has measured is started with
// one thin band, and its time says how the rest is drawn.

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace avgen::gpu {

// A band begins and ends on a multiple of this many rows. Screen derivatives (`fwidth`) came out unlike the whole pass's in
// bands of 8, 16, 22 and 90 rows and equal to the bit in bands of 32, 64, 96 and 128 (measured). The likely
// reason, not proved, is that the GPU draws in 32-pixel tiles.
inline constexpr std::uint32_t kBandRowStep = 32;

struct SliceTuning {
    // The evidence for both is in ADR-3274: buffers of 400 ms and more were stopped while something else used the GPU.
    double targetMs = 100.0;     // what a band aims for: few and large, as each costs 2 to 3 ms of GPU time
    double sliceAboveMs = 150.0; // a pass predicted under this is drawn whole
    double refuseAboveMs = 1000.0; // a second smallest band longer than this: the pass cannot be cut, the frame stops
    double fixedCapMs = 150.0;  // where bands are mostly a fixed cost (the vertex work, a wait), how far the target may rise
    std::uint32_t minRows = kBandRowStep; // a band's rows are a multiple of this
    double waitMs = 1.0;        // what waiting for a submission costs however little it holds
    double probePixels = 65536.0; // an unmeasured pass smaller than this is not worth a probe
    // A size never drawn, expected from another size's cost to be cheap: it still starts with a thin band, unless that cost
    // is under this share of `sliceAboveMs`. 0: always the thin band, since a wait costs a render next to nothing.
    double trustNewSize = 0.0;

    [[nodiscard]] static SliceTuning render() { return {}; }
    // The live window: a waited submission costs about 11 ms there (ADR-3064), so only a pass that would hold the display
    // up is cut, and in larger pieces.
    [[nodiscard]] static SliceTuning live() {
        SliceTuning t;
        t.targetMs = 60.0;
        t.sliceAboveMs = 90.0;
        t.fixedCapMs = 100.0;
        t.waitMs = 11.0;
        t.trustNewSize = 0.25; // the show's scale moves in mid-song, and a wait for each pass then would drop frames
        t.refuseAboveMs = 1.0e9; // the window goes on with whatever it can draw
        return t;
    }
    // After macOS stopped a buffer of this process: half of everything, for the rest of the session.
    [[nodiscard]] SliceTuning underPressure() const { return halved(); }
    // The window while a render of this process runs (ADR-3386): the two share the GPU, and a piece of the window's takes
    // several times its own length beside the render's.
    [[nodiscard]] SliceTuning besideRender() const { return halved(); }

private:
    [[nodiscard]] SliceTuning halved() const {
        SliceTuning t = *this;
        t.targetMs *= 0.5;
        t.sliceAboveMs *= 0.5;
        t.fixedCapMs *= 0.5;
        return t;
    }
};

// Whether a pass's rows cost alike. Even: every pixel does the same few reads (a tonemap, a copy), so one band speaks for the
// rest. Uneven, the default: geometry, anything that is dear only where something stands. March: uneven, and one edit can
// multiply its work without a limit (the steps through a fog or a field), so what it cost before a change says nothing.
enum class RowCost : std::uint8_t { Uneven, Even, March };

// ADR-3386: whether something changed that can make a cheap pass heavy from one frame to the next. Asked once a frame.
// An edit, another scene and a camera cut are such changes; a value a route, a cue, MIDI or a moving camera drives is not, and
// neither is a slider while it is held (its edit is made when it is let go).
class ChangeWatch {
public:
    struct Seen {
        std::uint64_t edits = 0; // the project's authored revision
        std::uint64_t world = 0; // which scene
        std::uint32_t cut = 0;   // Scene::camera.cutSerial
        friend bool operator==(const Seen&, const Seen&) = default;
    };
    // Render: every change counts, a wait costs next to nothing there. Window: a change that goes on (a scrub, a tool that
    // edits without pause) counts at most every `kAgainSeconds`, and once more for where it ended. Show: only edits do. Its
    // cameras cut and its cues swap scenes all the time, and a wait for each could drop a frame people see.
    enum class Place : std::uint8_t { Render, Window, Show };
    static constexpr double kAgainSeconds = 0.5;
    [[nodiscard]] bool note(const Seen& now, double seconds, Place place);

private:
    std::optional<Seen> last_;
    double noticedAt_ = -1.0e9;
    bool edited_ = false;
    bool viewChanged_ = false;
};

class BandWalk;

// What each pass costs, by label and size. One label may name passes of many sizes (a glow's levels), and a small one
// says little about a large one: part of its time is there whatever its size, and the clock charges it with whatever
// overlapped it. So a size answers for itself, within a factor of two, and lends its cost only to a size never drawn.
class SliceBook {
public:
    static constexpr std::size_t kSizes = 28; // a factor of two each: up to 16384 x 16384 and past it
    struct Cost {
        double ms = 0.0;       // the whole pass
        double pixels = 0.0;   // ... at this many pixels
        double peakRowMs = 0.0; // the dearest row its bands measured (0: never cut)
        double peakWidth = 0.0; // ... at this width
        std::uint32_t measuredAt = 0; // `changes()` when it was measured
    };
    // The predicted time of the whole pass at this size, or nothing when it was never measured at any.
    [[nodiscard]] std::optional<double> predict(std::string_view label, double pixels) const;
    // The dearest row of the pass at this size; 0 when unknown.
    [[nodiscard]] double peakRowMs(std::string_view label, std::uint32_t width, std::uint32_t height) const;

    enum class How : std::uint8_t { Whole, Bands, Probe };
    [[nodiscard]] How decide(std::string_view label, std::uint32_t width, std::uint32_t height, const SliceTuning& t,
                             RowCost cost = RowCost::Uneven) const;

    // ADR-3386: something changed that can make a cheap pass heavy. Every march, and every pass expected above
    // `kDoubtAboveMs`, starts with a thin band again until it is measured. A pass that
    // was cheaper is drawn whole once more, whatever it costs now.
    static constexpr double kDoubtAboveMs = 40.0;
    void changed() { ++changes_; }
    [[nodiscard]] std::uint32_t changes() const { return changes_; }
    [[nodiscard]] bool doubted(std::string_view label, double pixels, RowCost cost) const;

    // A whole pass, timed by the GPU. Rises at once, falls slowly. `drawnAt` is `changes()` when it was drawn: the clock
    // answers frames later, and an answer from before a change says nothing about a pass measured after it.
    void learnWhole(std::string_view label, double pixels, double ms, std::uint32_t drawnAt = 0xffffffffu);
    // A pass drawn in bands: its bands' own times, summed. Taken as it is: it was measured on an idle queue.
    void learnBands(std::string_view label, double pixels, double ms, double peakRowMs, double width);
    void clear() {
        costs_.clear();
        forgiven_.clear();
    }
    // The walk for a pass about to be cut; `probe`: as if nothing were known of its rows. A pass of this label and size
    // that had a slow band forgiven in this render is not forgiven another: heavy in every frame, it is refused.
    [[nodiscard]] BandWalk walk(std::string_view label, std::uint32_t width, std::uint32_t height, const SliceTuning& t,
                                RowCost cost, bool probe) const;
    void forgive(std::string_view label, double pixels);
    // Another render begins: every pass may be forgiven once again. A live session is one, and never refuses anyway.
    void newRender() { forgiven_.clear(); }
    // Whether a pass near this size was measured.
    [[nodiscard]] bool measured(std::string_view label, double pixels) const;
    // The cost that answers for this size.
    [[nodiscard]] const Cost* find(std::string_view label, double pixels) const;

private:
    struct Hash {
        using is_transparent = void;
        std::size_t operator()(std::string_view s) const { return std::hash<std::string_view>{}(s); }
    };
    using Sizes = std::array<Cost, kSizes>;
    std::unordered_map<std::string, Sizes, Hash, std::equal_to<>> costs_;
    std::unordered_set<std::string> forgiven_; // label and size class
    std::uint32_t changes_ = 0;
};

// The bands of one pass, one at a time: each is sized from how long the ones before it took.
class BandWalk {
public:
    struct Band {
        std::uint32_t begin = 0;
        std::uint32_t end = 0;
    };
    // `rowMs` is the dearest row known (0: nothing is known, start thin).
    BandWalk(std::uint32_t height, double rowMs, const SliceTuning& tuning, RowCost cost = RowCost::Uneven,
             bool mayForgive = true);
    [[nodiscard]] bool finished() const { return next_ >= height_; }
    [[nodiscard]] Band next() const; // the band to draw now
    void done(double ms);            // it was drawn, in this long
    // Two bands as small as a band gets ran past `refuseAboveMs`: cutting cannot help.
    [[nodiscard]] bool stuck() const { return stuck_; }
    // With `mayForgive`, the first such band is not believed: the band after it is `minRows`, and nothing goes out without a wait.
    // What the walk measured is then missing that band, and is not to be learnt.
    [[nodiscard]] bool forgave() const { return forgave_; }
    // The rows left would fit one piece even if they cost four times what the last ones did, and as much as the dearest row
    // known (ADR-3367): draw them without a wait. An unmeasured pass of uneven rows sends a sixteenth of itself at most.
    [[nodiscard]] bool restIsCheap() const;
    [[nodiscard]] Band rest() const { return {next_, height_}; }

    [[nodiscard]] double totalMs() const { return totalMs_; }
    [[nodiscard]] double longestMs() const { return longestMs_; }
    [[nodiscard]] double peakRowMs() const { return peakRowMs_; }
    [[nodiscard]] std::uint32_t bands() const { return bands_; }
    // What the pass would have taken in one piece: the bands' total less the part of each that is the same however few
    // rows it holds (a wait, the vertex work), counted once; rows not drawn yet count at the last band's cost.
    [[nodiscard]] double wholeMs() const;

private:
    [[nodiscard]] std::uint32_t aligned(double rows) const;
    [[nodiscard]] double unseenRows() const; // the most rows of an unmeasured pass that go out in one piece
    [[nodiscard]] double knownRowMs() const; // the dearest row an earlier frame measured, or 0 when it says nothing
    SliceTuning tuning_;
    std::uint32_t height_ = 0;
    std::uint32_t next_ = 0;
    std::uint32_t rows_ = 0;     // the next band's
    std::uint32_t lastRows_ = 0;
    double lastMs_ = 0.0;
    double rowMs_ = 0.0;         // the last band's rows, without the fixed part
    double fixedMs_ = 0.0;       // what a band costs whatever its rows, once two bands have shown it
    double minMs_ = 0.0;
    double totalMs_ = 0.0;
    double longestMs_ = 0.0;
    double peakRowMs_ = 0.0;
    std::uint32_t bands_ = 0;
    bool stuck_ = false;
    bool forgave_ = false;     // a band past the limit was not believed
    bool afterSlow_ = false;   // ... and it was the last one drawn
    double knownRowMs_ = 0.0; // the constructor's `rowMs`
    bool unmeasured_ = false; // nothing was known when the walk began
    RowCost cost_ = RowCost::Uneven;
    bool mayForgive_ = true;
};

// ADR-1805: how long one frame may go on measuring unknown passes. For a frame whose picture is thrown away (a render's
// warm-up): once the time is spent the frame stops, its other passes are not drawn, and the next frame goes on from the same
// row. The pieces are the ones a frame without a budget sends; only the frame they go out in differs.
//
// The next frame draws everything before that row again, so a pass is always measured behind the passes it reads. The pass
// that was stopped lacks its upper rows in that frame, so the frame ends with it: nothing is measured behind half a picture.
class MeasureBudget {
public:
    void set(double ms) { budgetMs_ = ms; } // 0: no limit
    [[nodiscard]] double limitMs() const { return budgetMs_; }
    void beginFrame();
    // The walk for a pass that must be measured now: where an earlier frame left it, or `fresh`. `changes` is the book's.
    [[nodiscard]] BandWalk walk(std::string_view label, std::uint32_t width, std::uint32_t height, std::uint32_t changes,
                                BandWalk fresh);
    // A band of that pass was drawn, in `ms`. True: the frame stops here. Every frame draws at least one, so it ends.
    [[nodiscard]] bool stopsAfter(double ms, std::string_view label, std::uint32_t width, std::uint32_t height,
                                  std::uint32_t changes, const BandWalk& walk);
    void measured(); // the last rows of that pass were drawn
    // The frame stopped with passes left to draw, so another is needed.
    [[nodiscard]] bool paused() const { return paused_; }

private:
    struct Left {
        std::string label;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t changes = 0;
        BandWalk walk;
    };
    double budgetMs_ = 0.0;
    double spentMs_ = 0.0;
    bool resumed_ = false; // the pass being measured lacks its upper rows in this frame
    bool paused_ = false;
    std::optional<Left> left_;
};

} // namespace avgen::gpu
