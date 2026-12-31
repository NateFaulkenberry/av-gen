#include "gpu/work_slicer.hpp"

#include "core/log.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>
#include <vector>

namespace avgen::gpu {

namespace {

// A copy of a pass's descriptor that one band may change.
struct BandPass {
    explicit BandPass(const wgpu::RenderPassDescriptor& from)
        : desc(from), colours(from.colorAttachments, from.colorAttachments + from.colorAttachmentCount) {
        if (from.depthStencilAttachment != nullptr) {
            depth = *from.depthStencilAttachment;
        }
        if (from.timestampWrites != nullptr) {
            stamps = *from.timestampWrites;
        }
    }

    // `first` and `last` say which end of the pass this band is.
    const wgpu::RenderPassDescriptor& band(const wgpu::RenderPassDescriptor& from, bool first, bool last) {
        for (std::size_t i = 0; i < colours.size(); ++i) {
            const auto& c = from.colorAttachments[i];
            colours[i].loadOp = first ? c.loadOp : wgpu::LoadOp::Load;
            colours[i].storeOp = last ? c.storeOp : wgpu::StoreOp::Store;
            if (!c.view) {
                colours[i].loadOp = c.loadOp; // a hole in the attachment list
                colours[i].storeOp = c.storeOp;
            }
        }
        desc.colorAttachments = colours.data();
        if (from.depthStencilAttachment != nullptr) {
            const auto& d = *from.depthStencilAttachment;
            if (d.depthLoadOp != wgpu::LoadOp::Undefined) {
                depth.depthLoadOp = first ? d.depthLoadOp : wgpu::LoadOp::Load;
                depth.depthStoreOp = last ? d.depthStoreOp : wgpu::StoreOp::Store;
            }
            if (d.stencilLoadOp != wgpu::LoadOp::Undefined) {
                depth.stencilLoadOp = first ? d.stencilLoadOp : wgpu::LoadOp::Load;
                depth.stencilStoreOp = last ? d.stencilStoreOp : wgpu::StoreOp::Store;
            }
            desc.depthStencilAttachment = &depth;
        }
        // The pass's own interval: its start on the first band, its end on the last.
        desc.timestampWrites = nullptr;
        if (from.timestampWrites != nullptr) {
            stamps = *from.timestampWrites;
            if (!first) {
                stamps.beginningOfPassWriteIndex = wgpu::kQuerySetIndexUndefined;
            }
            if (!last) {
                stamps.endOfPassWriteIndex = wgpu::kQuerySetIndexUndefined;
            }
            if (stamps.beginningOfPassWriteIndex != wgpu::kQuerySetIndexUndefined ||
                stamps.endOfPassWriteIndex != wgpu::kQuerySetIndexUndefined) {
                desc.timestampWrites = &stamps;
            }
        }
        return desc;
    }

    wgpu::RenderPassDescriptor desc;
    std::vector<wgpu::RenderPassColorAttachment> colours;
    wgpu::RenderPassDepthStencilAttachment depth{};
    wgpu::PassTimestampWrites stamps{};
};

bool slicingOff() {
    static const bool off = std::getenv("AVGEN_NO_SLICING") != nullptr; // the measurement arm: every pass whole
    return off;
}

} // namespace

WorkSlicer::WorkSlicer(Context& context) : context_(context) {
    // AVGEN_SLICE_ROWS=n: every pass of every renderer in bands of n rows, rounded up to a multiple of 32. The proof arm:
    // run any render, or the whole GPU suite, with it and the pictures are the ones without it.
    if (const char* rows = std::getenv("AVGEN_SLICE_ROWS")) {
        const auto asked = static_cast<std::uint32_t>(std::max(0, std::atoi(rows)));
        forcedRows_ = (asked + kBandRowStep - 1) / kBandRowStep * kBandRowStep;
        enabled_ = forcedRows_ != 0;
    }
}

void WorkSlicer::setEnabled(bool on) { enabled_ = on || std::getenv("AVGEN_SLICE_ROWS") != nullptr; }

void WorkSlicer::beginFrame() {
    openMs_ = 0.0;
    budget_.beginFrame();
    failure_.clear();
    tooHeavy_ = false;
    stats_ = Stats{};
}

void WorkSlicer::cut(wgpu::CommandEncoder& encoder, std::string_view label) {
    wgpu::CommandBuffer commands = context_.finishStamped(encoder, label);
    context_.submit(commands);
    encoder = context_.device().CreateCommandEncoder();
    openMs_ = 0.0;
    ++stats_.cuts;
}

bool WorkSlicer::cutAndWait(wgpu::CommandEncoder& encoder, std::string_view label) {
    const Context::CheckedRun run = context_.runChecked(encoder, label);
    encoder = context_.device().CreateCommandEncoder();
    openMs_ = 0.0;
    lastPieceMs_ = run.ms;
    ++stats_.waits;
    if (run.ms > stats_.longestMs) {
        stats_.longestMs = run.ms;
        stats_.longestLabel = label;
    }
    if (!run.ran) {
        fail(fmt::format("macOS stopped '{}' after {:.0f} ms", label, run.ms));
    }
    return run.ran;
}

void WorkSlicer::noteWhy(std::string_view label, std::uint32_t width, std::uint32_t height, RowCost cost) {
    if (!stats_.why.empty()) {
        return;
    }
    const double pixels = static_cast<double>(width) * height;
    const std::optional<double> ms = book_.predict(label, pixels);
    const SliceBook::Cost* c = book_.find(label, pixels);
    stats_.why = ms && c != nullptr ? fmt::format("{} at {}x{} expected {:.1f} ms, from {:.2f} ms at {:.0f} pixels", label, width,
                                                  height, *ms, c->ms, c->pixels)
                                    : fmt::format("{} at {}x{} never measured", label, width, height);
    if (book_.doubted(label, pixels, cost)) {
        stats_.why += ", before the last change";
    }
}

void WorkSlicer::pass(wgpu::CommandEncoder& encoder, const wgpu::RenderPassDescriptor& desc, std::string_view label,
                      std::uint32_t width, std::uint32_t height, FrameTimeline* timeline, const Draw& draw,
                      RowCost cost) {
    if (failed() || paused()) {
        return; // the frame is lost, or goes on in the next one: nothing heavy is added to it
    }
    const SliceTuning t = tuning();
    const double pixels = static_cast<double>(width) * height;
    SliceBook::How how = slicingOff() ? SliceBook::How::Whole : book_.decide(label, width, height, t, cost);
    if (forcedRows_ != 0 && height > forcedRows_) {
        how = SliceBook::How::Bands;
    }
    if (how != SliceBook::How::Whole) {
        noteWhy(label, width, height, cost);
        bands(encoder, desc, label, width, height, draw, how == SliceBook::How::Probe, cost);
        return;
    }
    const double ms = book_.predict(label, pixels).value_or(1.0);
    if (!slicingOff() && openMs_ > 0.0 && openMs_ + ms > t.sliceAboveMs) {
        noteWhy(label, width, height, cost);
        cut(encoder, fmt::format("before {}", label));
    }
    openMs_ += ms;
    if (timeline != nullptr && desc.timestampWrites != nullptr) {
        timeline->tagLastMark(label, pixels, book_.changes());
    }
    wgpu::RenderPassEncoder rp = encoder.BeginRenderPass(&desc);
    draw(rp, true);
    rp.End();
}

void WorkSlicer::bands(wgpu::CommandEncoder& encoder, const wgpu::RenderPassDescriptor& desc, std::string_view label,
                       std::uint32_t width, std::uint32_t height, const Draw& draw, bool probe,
                       RowCost cost) {
    if (probe) {
        log::debug("[gpu] measuring '{}' at {}x{} before drawing it", label, width, height);
    }
    const SliceTuning t = tuning();
    // On an idle queue, so a band's time is its own.
    if (!cutAndWait(encoder, fmt::format("before {}", label))) {
        return;
    }
    BandWalk walk = book_.walk(label, width, height, t, cost, probe);
    if (probe) {
        walk = budget_.walk(label, width, height, book_.changes(), walk);
    }
    bool first = true; // a pass an earlier frame began starts further down, with the pass's own load operations all the same
    BandPass pass(desc);
    ++stats_.slicedPasses;
    const auto drawBand = [&](BandWalk::Band b, bool first) {
        wgpu::RenderPassEncoder rp = encoder.BeginRenderPass(&pass.band(desc, first, b.end == height));
        rp.SetScissorRect(0, b.begin, width, b.end - b.begin);
        draw(rp, first);
        rp.End();
        ++stats_.bands;
    };
    if (forcedRows_ != 0) {
        for (std::uint32_t y = 0; y < height; y += forcedRows_) {
            const BandWalk::Band b{y, std::min(height, y + forcedRows_)};
            drawBand(b, y == 0);
            if (!cutAndWait(encoder, fmt::format("{} rows {}-{} of {}", label, b.begin, b.end, height))) {
                return;
            }
        }
        return;
    }
    while (!walk.finished()) {
        if (walk.restIsCheap()) {
            // the rest stays in the frame's encoder, and the frame's own checks answer for it
            const double left = walk.wholeMs() - walk.totalMs();
            drawBand(walk.rest(), first);
            openMs_ += std::max(left, 0.0);
            break;
        }
        const BandWalk::Band b = walk.next();
        drawBand(b, first);
        first = false;
        if (!cutAndWait(encoder, fmt::format("{} rows {}-{} of {}", label, b.begin, b.end, height))) {
            return;
        }
        const bool forgave = walk.forgave();
        walk.done(lastPieceMs_);
        if (walk.forgave() && !forgave) {
            book_.forgive(label, static_cast<double>(width) * height);
            log::warn("[gpu] '{}' took {:.0f} ms for rows {}-{} of {} ({} wide): once is not believed", label, lastPieceMs_,
                      b.begin, b.end, height, width);
        }
        if (walk.stuck()) {
            tooHeavy_ = true;
            fail(fmt::format("'{}' took {:.0f} ms for {} of its {} rows", label, walk.longestMs(), b.end - b.begin, height));
            log::error("[gpu] {}", failure_);
            return;
        }
        if (probe && budget_.stopsAfter(lastPieceMs_, label, width, height, book_.changes(), walk)) {
            return;
        }
    }
    if (probe) {
        budget_.measured();
    }
    if (walk.forgave()) {
        return; // the slow band's time is missing from the walk's: the pass is measured again
    }
    book_.learnBands(label, static_cast<double>(width) * height, walk.wholeMs(), walk.peakRowMs(), width);
}

} // namespace avgen::gpu
