#include "gpu/live_frame_check.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cstring>

namespace avgen::gpu {

LiveFrameCheck::LiveFrameCheck(Context& context, std::uint32_t slots) : context_(context) {
    slots_.reserve(std::max(slots, 1u));
    for (std::uint32_t i = 0; i < std::max(slots, 1u); ++i) {
        slots_.push_back(std::make_unique<Slot>());
    }
}

LiveFrameCheck::~LiveFrameCheck() {
    for (const std::uint32_t i : order_) {
        Slot& slot = *slots_[i];
        if (slot.inFlight && !slot.mapped) {
            (void)context_.waitFor(slot.future);
        }
    }
}

std::uint32_t LiveFrameCheck::inFlight() const { return static_cast<std::uint32_t>(order_.size()); }

bool LiveFrameCheck::arm(wgpu::CommandEncoder& encoder, std::string_view label) {
    armedSlot_ = -1;
    for (std::uint32_t i = 0; i < slots_.size(); ++i) {
        if (!slots_[i]->inFlight) {
            armedSlot_ = static_cast<std::int32_t>(i);
            break;
        }
    }
    if (armedSlot_ < 0) {
        ++stats_.unarmed;
        return false;
    }
    Slot& slot = *slots_[static_cast<std::size_t>(armedSlot_)];
    if (!slot.buffer) {
        wgpu::BufferDescriptor bd{};
        bd.label = "live-frame-check";
        bd.size = kSlotBytes;
        bd.usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst;
        slot.buffer = context_.device().CreateBuffer(&bd);
    }
    // The earlier buffers' stamps first, then this buffer's own as its very last command: it lands only if everything
    // encoded before it ran.
    slot.ledger = context_.claimLedger(encoder, slot.buffer, kLedgerOffset);
    slot.stamp = context_.encodeExecutionStamp(encoder, slot.buffer, 0);
    slot.label = label;
    ++stats_.armed;
    return true;
}

void LiveFrameCheck::submitted() {
    if (armedSlot_ < 0) {
        return;
    }
    const auto index = static_cast<std::uint32_t>(armedSlot_);
    armedSlot_ = -1;
    Slot& slot = *slots_[index];
    slot.mapped = false;
    slot.failed = false;
    const std::uint64_t bytes = kLedgerOffset + slot.ledger.tokens.size() * Context::kExecutionStampBytes;
    // The callback fires from processEvents() on this thread, so the slot needs no synchronisation.
    slot.future = slot.buffer.MapAsync(wgpu::MapMode::Read, 0, static_cast<std::size_t>(bytes),
                                       wgpu::CallbackMode::AllowProcessEvents,
                                       [s = &slot](wgpu::MapAsyncStatus status, wgpu::StringView) {
                                           s->mapped = true;
                                           s->failed = status != wgpu::MapAsyncStatus::Success;
                                       });
    slot.inFlight = true;
    order_.push_back(index);
}

LiveFrameCheck::Report LiveFrameCheck::poll() {
    Report report;
    if (order_.empty()) {
        return report;
    }
    context_.processEvents();
    // Oldest first, and stop at the first still in flight: frames are reported in the order they were submitted.
    while (!order_.empty() && slots_[order_.front()]->mapped) {
        Slot& slot = *slots_[order_.front()];
        order_.erase(order_.begin());
        slot.inFlight = false;
        if (slot.failed) {
            continue; // a map that failed proves nothing either way (the device is going away)
        }
        const std::uint64_t bytes = kLedgerOffset + slot.ledger.tokens.size() * Context::kExecutionStampBytes;
        const auto* data = static_cast<const std::uint8_t*>(slot.buffer.GetConstMappedRange(0, static_cast<std::size_t>(bytes)));
        std::string missing;
        if (data == nullptr) {
            slot.buffer.Unmap();
            continue;
        }
        std::uint64_t landed = 0;
        std::memcpy(&landed, data, sizeof landed);
        if (landed != slot.stamp) {
            // The ledger copy is in that same buffer, so it did not run either.
            missing = fmt::format("{} (the frame's last buffer, of {} stamped)", slot.label, slot.ledger.tokens.size() + 1);
        } else {
            missing = Context::checkLedger(slot.ledger, data + kLedgerOffset);
        }
        slot.buffer.Unmap();
        ++report.checked;
        ++stats_.checked;
        if (missing.empty()) {
            stats_.consecutiveNotRun = 0;
            continue;
        }
        ++report.notRun;
        ++stats_.notRun;
        ++stats_.consecutiveNotRun;
        if (report.missing.empty()) {
            report.missing = missing;
        }
        context_.reportWindowFrameNotExecuted(fmt::format("live frame, buffer(s) [{}]", missing));
    }
    return report;
}

} // namespace avgen::gpu
