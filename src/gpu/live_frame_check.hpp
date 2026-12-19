#pragma once

// ADR-3061: did the GPU run the live editor's frames?
//
// The offline paths prove every frame (ADR-2131 stamps the last buffer, ADR-2700's ledger every buffer before it) because
// they read the frame back. The live editor read nothing back: its frame went to the swapchain, and when macOS aborted a
// command buffer (kIOGPUCommandBufferCallbackErrorHang) and then ignored every later submission (...SubmissionsIgnored,
// 7,903 of them in one Neon Dreams open), the window froze on a half-drawn frame while the run reported "GPU errors: 0".
//
// This is the same proof for a frame that is not read back. `arm` goes at the end of the frame's final encoder: it
// claims the ledger (every stamped buffer since the last claim, ADR-2700) into a small mappable buffer and stamps the
// final buffer itself after it. `submitted` starts the map. `poll`, once a frame, never blocks: a landed slot whose
// copies do not match is a frame the GPU did not run, `Context::reportNotExecuted` counts it in the GPU errors, and the
// caller is told so it can recover. With every slot still in flight the frame goes unarmed and its buffers stay in the
// ledger for the next claim, so no buffer goes unchecked; the check costs two small copies and one map per frame.

#include "gpu/context.hpp"

#include <webgpu/webgpu_cpp.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::gpu {

class LiveFrameCheck {
public:
    explicit LiveFrameCheck(Context& context, std::uint32_t slots = 4);
    ~LiveFrameCheck(); // waits for the maps in flight, so no callback fires into a destroyed slot
    LiveFrameCheck(const LiveFrameCheck&) = delete;
    LiveFrameCheck& operator=(const LiveFrameCheck&) = delete;

    // At the end of the frame's final encoder, just before `Finish`. False when every slot is in flight (the frame is
    // then checked with the next armed one, through the ledger) -- a final buffer that was never armed is not proved.
    bool arm(wgpu::CommandEncoder& encoder, std::string_view label);
    // After the final buffer's submit: starts the armed slot's map. A no-op when `arm` returned false.
    void submitted();

    struct Report {
        std::uint32_t checked = 0; // frames whose result landed this poll
        std::uint32_t notRun = 0;  // ... of which the GPU did not run every buffer
        std::string missing;       // the first failure's buffers, for the log
    };
    // Never blocks. Pumps the device's events and checks every slot that has landed, oldest first.
    Report poll();

    struct Stats {
        std::uint64_t armed = 0;
        std::uint64_t unarmed = 0;   // frames with every slot in flight
        std::uint64_t checked = 0;
        std::uint64_t notRun = 0;
        std::uint64_t consecutiveNotRun = 0; // since the last frame that ran
    };
    [[nodiscard]] const Stats& stats() const { return stats_; }
    [[nodiscard]] std::uint32_t inFlight() const;

private:
    struct Slot {
        wgpu::Buffer buffer;
        wgpu::Future future{};
        std::uint64_t stamp = 0;
        Context::LedgerClaim ledger;
        std::string label;
        bool inFlight = false;
        bool mapped = false;
        bool failed = false;
    };
    static constexpr std::uint64_t kLedgerOffset = Context::kExecutionStampBytes;
    static constexpr std::uint64_t kSlotBytes = kLedgerOffset + Context::kLedgerClaimBytes;

    Context& context_;
    std::vector<std::unique_ptr<Slot>> slots_;
    std::vector<std::uint32_t> order_; // in-flight slots, oldest first
    std::int32_t armedSlot_ = -1;
    Stats stats_{};
};

} // namespace avgen::gpu
