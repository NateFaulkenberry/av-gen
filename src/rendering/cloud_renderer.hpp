#pragma once

// ADR-1289: the cloud Environment. ADR-2100 (Cloud Environment v2): three passes over the lit frame.
//   1. `clouds`           -- the march, at `Clouds::resolution` of the frame, into a premultiplied colour target and a
//                            depth target (the cloud's transmittance-weighted distance, and the scene depth it was
//                            cut against). Steps are jittered per pixel and per frame.
//   2. `clouds.resolve`   -- temporal accumulation: last frame's result reprojected by the cloud's own depth, clamped
//                            to this frame's neighbourhood, blended by `Clouds::temporal`. Skipped when that is 0.
//   3. `clouds.composite` -- a depth-aware upsample to the frame's resolution, composited premultiplied into HDR.
// The lobes are binned on an xz grid once when they change, so a sample reads only the lobes near it; the shape noise
// is a tiling 64^3 texture built once per process.

#include "rendering/cloud_march_quality.hpp"
#include "rendering/environment_renderer.hpp"

#include <glm/glm.hpp>
#include <webgpu/webgpu_cpp.h>

#include <array>
#include <cstdint>
#include <vector>

namespace avgen::gpu {
class Context;
}

namespace avgen::scene {
struct CloudLobe;
}

namespace avgen::rendering {

// ADR-2100: the lobe bins, built on the CPU (public for the unit test).
struct CloudLobeBins {
    glm::vec2 origin{0.0f};  // xz of the grid's corner
    float cellSize = 1.0f;   // metres
    std::uint32_t nx = 0;
    std::uint32_t nz = 0;
    // nx*nz (offset, packed) pairs, then the lobe indices. ADR-2101: packed = count (bits 0..7) | the column's lowest
    // lobe bottom (bits 8..19) | its highest lobe top (bits 20..31), both quantised over [yLo, yHi] (kBinCountMask etc.)
    std::vector<std::uint32_t> words;
    float yLo = 0.0f;                 // the lobes' vertical extent, as the renderer's box has it
    float yHi = 0.0f;
    std::uint32_t truncated = 0;      // cells that held more lobes than the renderer reads (the extra are dropped)
    std::uint32_t halosDropped = 0;   // ADR-2123: mist halo entries a full cell had no room for (bodies always first)
};
inline constexpr std::uint32_t kMaxLobesPerCell = 128; // ADR-2123 (was 64): room for the mist halos
inline constexpr std::uint32_t kMaxBinCellsPerSide = 128; // ADR-2105 (was 64)
inline constexpr std::uint32_t kMaxBinCellsPerSideSplit = 512; // ADR-2114: the finest grid an overfull cell splits to
inline constexpr std::uint32_t kBinCountMask = 0xFFu;
// ADR-2112: `bobReach` (per formation, metres) widens a riding lobe's footprint and height range by how far its
// formation can move, so the bins built once still hold it wherever it bobs.
// ADR-2123: `grow` (>= 1) is the lobes' mist halo as a multiple of their radius; a cell lists the lobes whose bodies
// cover it first (split per ADR-2114 until they fit) and then, in the room left, the lobes only their halo reaches.
[[nodiscard]] CloudLobeBins binCloudLobes(const std::vector<scene::CloudLobe>& lobes,
                                          const std::vector<glm::vec3>& bobReach = {}, float grow = 1.0f);

// ADR-2111: the march's per-frame jitters from FrameTime::frameNonce (x = the step offset, y = the light taps'),
// each a low-discrepancy sequence per FRAME at 24, 30 and 60 fps (public for the unit test).
[[nodiscard]] glm::vec2 cloudFrameJitter(std::uint32_t frameNonce);

// ADR-2131: the march in bands of rows, each its own submission, so no command buffer runs past the macOS GPU watchdog
// (~5 s: past it the buffer is aborted and the process's later submissions are ignored, and the frames come back
// black with no error). A band's cost is counted as march pixels * steps * (1 + light taps); 2^30 of them took ~0.6 s
// in Neon Dreams' heaviest measured view (Apple M-series, 192 steps, 8 taps, 3 erosion octaves), so a band has about
// 8x headroom. A live march (half resolution, ~96 steps) is one band, as before.
inline constexpr std::uint64_t kCloudMarchUnitsPerSubmit = 1ull << 30;
// ADR-2445: an offline frame's march is cut finer, because a loaded GPU stretched a one-band 120-510 ms march into the OS
// watchdog (the 2^30 budget only guards the ~5 s unloaded limit). ADR-2472: 2^27 (~75 ms a band at the same measured rate),
// not 2^26, because every extra band costs the march 36-54% more GPU time; it keeps a cold 960x540 march in four bands and
// lets a steady frame's 480x270 march run as one (~100 ms), which is what the Neon Dreams bench frame is.
inline constexpr std::uint64_t kCloudMarchUnitsPerSubmitOffline = 1ull << 27;
// ADR-2710: and an offline march's slowest band is held to this many milliseconds of wall time, whatever the work it holds
inline constexpr double kCloudMarchBandTargetMs = 25.0;
[[nodiscard]] std::uint32_t cloudMarchBands(std::uint32_t marchWidth, std::uint32_t marchHeight, int steps,
                                            int lightSteps, std::uint64_t unitsPerSubmit = kCloudMarchUnitsPerSubmit);

// ADR-2100: the tiling shape-noise volume, kCloudNoiseSize^3 RGBA8 (R Perlin-Worley, G Worley fbm at 4/8/16 cells,
// B at 8/16/32, A Perlin fbm). Deterministic; built once per process.
inline constexpr std::uint32_t kCloudNoiseSize = 64;
[[nodiscard]] const std::vector<std::uint8_t>& cloudNoiseVolume();

// ADR-3441: the rounds of march and resolve a cloud with no history is converged over, in one frame. Measured: see the ADR.
inline constexpr int kCloudConvergeRounds = 12;

class CloudRenderer final : public EnvironmentRenderer {
public:
    [[nodiscard]] std::string_view name() const override { return "clouds"; }
    // ADR-2202: in Draft the march is replaced by a flat cloud layer (one evaluation of the sea's surface per pixel at
    // its mean height, no light march), or not drawn at all. Both are compiled with the march, at load.
    [[nodiscard]] DraftDeclaration draftDeclaration() const override {
        // Reduced (the default, coordinator ruling 2026-11-29): the real march on the live ladder's cheap cloud arms.
        // StandIn is an explicit opt-in until the stand-in hides what lies below the deck (the first B-item).
        return {"clouds", "Clouds", DraftTreatment::Reduced,
                "stand-in, does not hide geometry below the deck; brightness approximate",
                static_cast<std::uint8_t>(draftBit(DraftTreatment::Full) | draftBit(DraftTreatment::Reduced) |
                                          draftBit(DraftTreatment::StandIn) | draftBit(DraftTreatment::Hidden))};
    }
    [[nodiscard]] bool wants(const scene::Scene& scene) const override;
    void encode(const EnvironmentFrame& frame) override;
    [[nodiscard]] Result<void> reload(gpu::ShaderLibrary& shaders) override;

    [[nodiscard]] Result<void> init(gpu::Context& context, gpu::ShaderLibrary& shaders, wgpu::TextureFormat hdrFormat);
    [[nodiscard]] bool ready() const { return static_cast<bool>(march_) && static_cast<bool>(composite_); }
    // ADR-2131: the bands the last frame's march was split into (1 = one pass, as before), and a test's budget
    [[nodiscard]] std::uint32_t lastMarchBands() const { return lastMarchBands_; }
    // ADR-3441: the rounds the last march ran (1 = one, as any frame with a history)
    [[nodiscard]] int lastRounds() const { return lastRounds_; }
    // ADR-2380: the last frame composited the cached march instead of marching
    [[nodiscard]] bool lastMarchSkipped() const { return lastMarchSkipped_; }
    [[nodiscard]] std::uint64_t marchUnitsPerSubmit() const { return unitsPerSubmit_; }
    void setMarchUnitsPerSubmit(std::uint64_t units) { unitsPerSubmit_ = units; }
    // ADR-2710: with a target above zero the march is cut into as many bands as keep its slowest band under that many
    // milliseconds of wall time, learned from the bands of the frames before (the count only ever rises above the
    // budget's own). Zero (the default, and every live renderer) is the budget alone. The picture does not depend on it.
    void setMarchBandTargetMs(double ms) { bandTargetMs_ = ms; }
    [[nodiscard]] double marchBandMs() const { return lastBandMaxMs_; }
    // ADR-3064, the live editor's march: timed (ADR-2710) only when the work budget bands it, i.e. only when it is heavy; a
    // march the budget leaves whole is one pass in the frame's buffer, unwaited. A timed live march starts on an idle
    // queue. Off: a render's march, unchanged.
    void setMarchLiveTiming(bool on) { liveTiming_ = on; }
    // the last march was cut and waited to the band target
    [[nodiscard]] bool lastMarchTimed() const { return lastMarchTimed_; }
    // ADR-2581: what the volume composite reads to keep the air from being drawn over cloud it lies behind. The
    // composited colour (premultiplied, alpha = coverage) and the march depth (R = the cloud's transmittance-weighted
    // ray distance in metres, 0 where there is none), both at the march's resolution. Valid only when `drawn()`: it
    // says the last encode composited a cloud this frame; SceneRenderer clears it before the Environment seam.
    void clearDrawn() { drawn_ = false; }
    [[nodiscard]] bool drawn() const { return drawn_; }
    [[nodiscard]] const wgpu::TextureView& airColourView() const { return airColourView_; }
    [[nodiscard]] const wgpu::TextureView& airDepthView() const { return marchDepthView_; }

private:
    [[nodiscard]] Result<void> createPipelines(gpu::ShaderLibrary& shaders);
    void ensureTargets(std::uint32_t w, std::uint32_t h);

    gpu::Context* context_ = nullptr;
    wgpu::TextureFormat hdrFormat_ = wgpu::TextureFormat::RGBA16Float;
    wgpu::BindGroupLayout marchLayout_;
    wgpu::BindGroupLayout resolveLayout_;
    wgpu::BindGroupLayout compositeLayout_;
    wgpu::BindGroupLayout compositeSeeLayout_; // ADR-3446
    wgpu::RenderPipeline compositeSee_;        // ADR-3446: the composite over see-through surfaces
    wgpu::BindGroupLayout seeOverLayout_;      // ADR-3446: that layer over the frame by itself, for a frame
    wgpu::RenderPipeline seeOver_;             // whose clouds were left undrawn
    wgpu::RenderPipeline march_;
    wgpu::RenderPipeline standIn_; // ADR-2202: the flat layer (fs_clouds_standin), built with the march
    DraftTreatment lastTreatment_ = DraftTreatment::Full;
    wgpu::RenderPipeline resolve_;
    wgpu::RenderPipeline composite_;
    wgpu::Buffer uniforms_;
    wgpu::Buffer lobes_;
    wgpu::Buffer bins_;
    wgpu::Texture noise_;
    wgpu::TextureView noiseView_;
    wgpu::Sampler repeatSampler_;
    wgpu::Sampler clampSampler_;
    std::uint64_t lobesKey_ = 0;
    std::uint32_t lobeCount_ = 0;
    CloudLobeBins bins_cpu_;
    CloudLobeBins farBins_;          // ADR-2104: the far lobe set's grid (its words follow the hero grid's)
    std::uint32_t farWordBase_ = 0;
    bool farOn_ = false;
    float heroYLo_ = 0.0f;
    float heroYHi_ = 0.0f;
    glm::vec3 boxMin_{0.0f};
    glm::vec3 boxMax_{0.0f};

    // the reduced-resolution targets: this frame's march (colour, depth) and the history ping-pong
    std::uint32_t marchW_ = 0;
    std::uint32_t marchH_ = 0;
    wgpu::Texture marchColor_;
    wgpu::TextureView marchColorView_;
    wgpu::Texture marchDepth_;
    wgpu::TextureView marchDepthView_;
    std::array<wgpu::Texture, 2> history_{};
    std::array<wgpu::TextureView, 2> historyView_{};
    std::uint32_t lastMarchBands_ = 0;
    std::uint64_t unitsPerSubmit_ = kCloudMarchUnitsPerSubmit;
    double bandTargetMs_ = 0.0;      // ADR-2710
    std::vector<float> rowMs_;       // ADR-2710: the learned cost of each march row, in milliseconds
    double lastBandMaxMs_ = 0.0;
    bool liveTiming_ = false;   // ADR-3064
    bool lastMarchTimed_ = false; // ADR-3064
    int historyIndex_ = 0;     // the one written last frame
    bool historyValid_ = false;
    glm::mat4 lastViewProj_{1.0f};
    double lastTime_ = -1e30;
    // ADR-2380: the amortised march's cache -- what the last march depended on, how many frames it has converged
    // over, and which target holds its result.
    std::uint64_t amortizeKey_ = 0;
    int amortizeFrames_ = 0;
    int amortizeSkipped_ = 0;
    bool amortizeCached_ = false;
    bool lastMarchSkipped_ = false;
    int lastRounds_ = 1;                 // ADR-3441
    int parkedSteps_ = 0;                // ADR-3441: live frames drawn at one instant, so their jitter still moves
    std::uint64_t seenScene_ = ~0ull;    // ADR-3441: the last scene drawn, so a window converges only a new one
    void encodeClouds(const EnvironmentFrame& frame);
    void layOverSeeThrough(const EnvironmentFrame& frame);
    bool drawn_ = false;                 // ADR-2581
    wgpu::TextureView airColourView_;    // the colour the last composite read
};

} // namespace avgen::rendering
