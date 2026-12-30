#pragma once

// ADR-3274: no command buffer runs long, whatever the picture's size or tier.
//
// Every render pass whose cost grows with the picture goes through `encodePass`. The slicer behind it knows what each
// pass costs (gpu/slice_plan.hpp) and draws it one of two ways:
//   - whole, as it always was: one pass in the frame's encoder. When the work gathered in that encoder would run long,
//     the encoder is submitted first; nothing is waited for;
//   - in bands of rows: each band is its own pass under a scissor, submitted alone, waited for, and proved to have run.
//     The first band keeps the pass's own load operations and the others load what is there, so the picture is the same
//     byte for byte.
// A band that did not run ends the frame's work there: nothing more is submitted for it, because after a second discarded
// buffer macOS ignores the process (ADR-2701). `failed()` says so and the frame's owner reports it.
//
// What may go through it: a pass whose fragments depend on nothing drawn in the same pass outside their own pixel. That
// is every render pass of the frame: one that read its own target would be a validation error. Its `draw` is called once
// per band and must encode the same commands each time; it is told which call is the first, for counters.

#include "gpu/context.hpp"
#include "gpu/frame_timeline.hpp"
#include "gpu/slice_plan.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace avgen::gpu {

class WorkSlicer {
public:
    explicit WorkSlicer(Context& context);

    // Off (a renderer nobody set up): every pass whole, never submitted here.
    void setEnabled(bool on);
    [[nodiscard]] bool enabled() const { return enabled_; }
    void setTuning(const SliceTuning& tuning) { tuning_ = tuning; }
    [[nodiscard]] const SliceTuning& baseTuning() const { return tuning_; }
    // The tuning now in force: halved once macOS has stopped a buffer of this process, and for the window while a render of
    // this process runs. Both at once halve it once.
    [[nodiscard]] SliceTuning tuning() const {
        return context_.underPressure() ? tuning_.underPressure() : besideRender_ ? tuning_.besideRender() : tuning_;
    }
    void setBesideRender(bool on) { besideRender_ = on; }
    // ADR-3386: a frame begins, with what it shows. A change since the last one makes the passes it can make heavy be measured
    // again (`ChangeWatch`, `SliceBook::changed`).
    void watch(const ChangeWatch::Seen& now, double seconds, ChangeWatch::Place place) {
        if (watch_.note(now, seconds, place)) {
            book_.changed();
        }
    }
    // Tests: cut every pass, at this many rows a band (a multiple of `kBandRowStep`), whatever it costs. 0 is off.
    void forceRows(std::uint32_t rows) { forcedRows_ = rows; }

    void beginFrame();
    // A renderer this frame draws inside its own (a portal's world) stopped: so does this one.
    void adoptFailure(const WorkSlicer& inner) {
        if (inner.failed() && !failed()) {
            failure_ = inner.failure_;
            tooHeavy_ = inner.tooHeavy_;
        }
    }

    // A frame whose picture is thrown away: stop it once it has measured for this long, and go on in the next (0: never stop).
    // While `paused()`, nothing more of the frame is drawn, and its picture is not a picture.
    void setMeasureBudget(double ms) { budget_.set(ms); }
    [[nodiscard]] bool paused() const { return budget_.paused(); }
    // The passes that may be dear are measured again: what draws them has changed (their programs were still compiling).
    void doubt() { book_.changed(); }

    using Draw = std::function<void(wgpu::RenderPassEncoder&, bool first)>;
    void pass(wgpu::CommandEncoder& encoder, const wgpu::RenderPassDescriptor& desc, std::string_view label,
              std::uint32_t width, std::uint32_t height, FrameTimeline* timeline, const Draw& draw,
              RowCost cost = RowCost::Uneven);
    // Submits what `encoder` holds without waiting for it, and starts a new one.
    void cut(wgpu::CommandEncoder& encoder, std::string_view label);
    // The same, waited for and proved. False ends the frame's work.
    bool cutAndWait(wgpu::CommandEncoder& encoder, std::string_view label);
    [[nodiscard]] double lastPieceMs() const { return lastPieceMs_; }
    // Submitted elsewhere (a fixed split): the encoder is empty again.
    void noteCut() { openMs_ = 0.0; }

    // This frame stopped: a piece did not run, or could not be made small enough.
    [[nodiscard]] bool failed() const { return !failure_.empty(); }
    [[nodiscard]] const std::string& failure() const { return failure_; }
    [[nodiscard]] bool tooHeavy() const { return tooHeavy_; } // ... the second kind: the GPU is fine

    void learnWhole(std::string_view label, double pixels, double ms, std::uint32_t drawnAt) { book_.learnWhole(label, pixels, ms, drawnAt); }
    [[nodiscard]] const SliceBook& book() const { return book_; }
    // What another slicer on this device measured, instead of measuring it again. It decides how passes are cut, never
    // what they draw.
    void adoptBook(const SliceBook& book) { book_ = book; }

    struct Stats {
        std::uint32_t slicedPasses = 0; // this frame
        std::uint32_t bands = 0;
        std::uint32_t cuts = 0;         // submissions without a wait
        std::uint32_t waits = 0;        // submissions waited for
        double longestMs = 0.0;         // the longest waited piece
        std::string longestLabel;
        std::string why;                // the first pass that was cut or submitted ahead of, and the cost it was expected to have
    };
    [[nodiscard]] const Stats& stats() const { return stats_; }

private:
    void bands(wgpu::CommandEncoder& encoder, const wgpu::RenderPassDescriptor& desc, std::string_view label,
               std::uint32_t width, std::uint32_t height, const Draw& draw, bool probe, RowCost cost);
    void noteWhy(std::string_view label, std::uint32_t width, std::uint32_t height, RowCost cost);
    void fail(std::string why) { failure_ = std::move(why); }

    Context& context_;
    SliceBook book_;
    SliceTuning tuning_ = SliceTuning::render();
    ChangeWatch watch_;
    MeasureBudget budget_;
    bool besideRender_ = false;
    bool enabled_ = false;
    std::uint32_t forcedRows_ = 0;
    double openMs_ = 0.0; // predicted work in the encoder being filled
    double lastPieceMs_ = 0.0;
    std::string failure_;
    bool tooHeavy_ = false;
    Stats stats_;
};

// One render pass of the frame, `width` by `height`. `timeline` may be null, and so may its slicer: then this is
// BeginRenderPass, `draw`, End. The label is the descriptor's. `cost` is Even only where
// every pixel does a few reads, so what the picture shows cannot make some rows many times dearer (ADR-3367), and March where an
// edit can multiply the steps (ADR-3386).
template <typename Draw>
void encodePass(FrameTimeline* timeline, wgpu::CommandEncoder& encoder, const wgpu::RenderPassDescriptor& desc,
                std::uint32_t width, std::uint32_t height, Draw&& draw, RowCost cost = RowCost::Uneven) {
    WorkSlicer* slicer = timeline != nullptr ? timeline->slicer() : nullptr;
    if (slicer == nullptr || !slicer->enabled()) {
        wgpu::RenderPassEncoder rp = encoder.BeginRenderPass(&desc);
        draw(rp, true);
        rp.End();
        return;
    }
    const std::string_view label = desc.label.data == nullptr ? std::string_view("pass")
                                   : desc.label.length == WGPU_STRLEN ? std::string_view(desc.label.data)
                                                                      : std::string_view(desc.label.data, desc.label.length);
    slicer->pass(encoder, desc, label, width, height, timeline, std::ref(draw), cost);
}

} // namespace avgen::gpu
