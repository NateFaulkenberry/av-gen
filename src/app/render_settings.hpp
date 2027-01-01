#pragma once

// Offline render settings (milestone 1.0, ADR-020): what to render, at which size and rate,
// over which time range, and where. Stored in the project under "render" (optional) and
// overridable from the CLI. GPU-free; the RenderJob executes it.

#include "core/error.hpp"
#include "rendering/draft.hpp"
#include "scene/camera_move.hpp"
#include "scene/detail_limits.hpp"

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::scene {
struct Scene;
}

namespace avgen::pathtrace {
struct TraceSettings;
}


namespace avgen::app {

struct FrameRange;

// PngSequence: display-referred 8-bit PNGs after tone mapping. ExrSequence: scene-linear half
// EXRs from the HDR target before tone mapping (compositing/grading). Video: see VideoWriter.
enum class RenderOutput : std::uint8_t { PngSequence, Video, ExrSequence };
[[nodiscard]] const char* renderOutputName(RenderOutput output); // "sequence" | "video" | "exr"
// ADR-2152: every output, in enumerator order (the feature list's `render.<output>`), and every spelling
// `render.output` accepts with the output it names (the project schema's enum). "png" is read as the PNG sequence and
// written back as "sequence".
[[nodiscard]] std::span<const RenderOutput> allRenderOutputs();
struct RenderOutputSpelling {
    std::string_view name;
    RenderOutput output;
};
[[nodiscard]] std::span<const RenderOutputSpelling> renderOutputSpellings();
[[nodiscard]] bool isSequence(RenderOutput output);

// ADR-2231: the camera a render, a headless run or a lab case looks through. A reproducible INPUT, like the tier and
// the range: before it existed a lab case's `camera` was parsed, saved and applied by nothing, and `--live-profile
// --camera` wrote the name into its record without selecting anything.
//
//   Film  -- the director's answer (shots, events, the default camera). Every render that does not ask.
//   Named -- one of the composition's authored cameras (`cameraDirection.cameras`, by display name or slug), pinned
//            for the whole run whatever the director does: the camera's own pose and lens, evaluated every frame,
//            so a keyed or following camera still moves. An unknown name is an error that lists the names.
//   Pose  -- a fixed eye and aim (a lab case's `camera {eye, aim}`); `fovDegrees` 0 keeps the film's field of view.
//   Move  -- ADR-2770: a camera move that belongs to this render alone (an orbit, or a keyed path of eye/aim/fov), in
//            seconds from the range's first frame. It drives the same editor viewpoint a Pose does, a pose per frame, so
//            the project and the scene are never touched. It has no command-line spelling: the API's render request and
//            its provenance carry it.
//
// Applied through the composition's viewport view (ADR-391's Through and Editor), which a job's fresh engine
// otherwise never sets: so the film is still the only thing a render sees unless the render names a camera.
struct RenderCamera {
    enum class Kind : std::uint8_t { Film, Named, Pose, Move };
    Kind kind = Kind::Film;
    std::string name;
    float eye[3] = {0.0f, 0.0f, 0.0f};
    float aim[3] = {0.0f, 0.0f, 0.0f};
    float fovDegrees = 0.0f;
    scene::CameraMove move; // Kind::Move

    [[nodiscard]] bool film() const { return kind == Kind::Film; }
    [[nodiscard]] static RenderCamera named(std::string cameraName);
    [[nodiscard]] static RenderCamera pose(const float eyeXyz[3], const float aimXyz[3], float fov = 0.0f);
    [[nodiscard]] static RenderCamera moving(scene::CameraMove move);
    friend bool operator==(const RenderCamera&, const RenderCamera&) = default;
};
// "film", "camera 'Valley Wide'", "pose eye (1, 2, 3) aim (0, 1, 0)".
[[nodiscard]] std::string describeRenderCamera(const RenderCamera& camera);
// `--camera-pose`: "ex,ey,ez,ax,ay,az" or with a seventh number, the vertical field of view in degrees.
[[nodiscard]] Result<RenderCamera> parseCameraPose(std::string_view text);
// The command-line flags that reproduce `camera` (empty for Film), with a leading space: " --camera 'Valley Wide'".
[[nodiscard]] std::string renderCameraFlags(const RenderCamera& camera);


// ADR-255 + ADR-182: what `--aov shadow` needs before its output is a measurement rather than a
// constant. A free function, and here rather than on the render job, so the preconditions can be
// tested without a GPU -- a refusal nobody can exercise is a refusal nobody knows still works.
//
// Two conditions, and the second was found by running the arm rather than by reasoning about it:
//   * the scene must have an enabled directional light that CASTS. Without one the shadow-map term
//     is the constant 1.0, and a plane of 1.0 in a valid EXR of the right size is the exact failure
//     ADR-242 refused an approximated shadow AOV over.
//   * the shadow passes must not be disabled. `--disable shadows` skips the cascade passes and the
//     mask pass samples the atlas they would have drawn: an undrawn depth atlas reads as an
//     occluder in front of everything, so the exported plane came back marking 28.9% of the frame
//     shadowed against 4.6% in the same render with shadows on. Inverted, plausible, and silent.
[[nodiscard]] Result<void> shadowAovPreconditions(const scene::Scene& scene,
                                                  std::string_view disabledPasses);

struct RenderSettings {
    std::uint32_t width = 1920;
    std::uint32_t height = 1080;
    double fps = 60.0;
    double startSeconds = 0.0;
    double endSeconds = -1.0;          // < 0: the audio duration, else the timeline duration, else 10 s
    RenderOutput output = RenderOutput::PngSequence;
    std::filesystem::path outputPath;  // directory (sequence) or file (video); relative to the project
    std::string pattern = "frame_{:06d}.png"; // fmt pattern with the frame index (sequence)
    // ADR-2492: the number the range's first frame is written under (frameFile / aovFile add it to the index). 0 for
    // every render but a resumed one, which starts part-way into its range and keeps the range's numbering. Not
    // persisted: it describes one run, not the project.
    std::uint64_t firstFrameNumber = 0;
    // ADR-2701: start at the first frame the output folder lacks (a png/exr sequence). `--resume`; one run's request, not
    // the project's, so not persisted. `RenderJob::start` (and `--hybrid`, before its job) turns it into the range.
    bool resume = false;
    std::string codec = "h264";        // video codec id (see assets/video_writer.hpp)
    std::string backend = "auto";      // "auto" | "native" | "ffmpeg"
    int quality = 80;                  // 0..100
    bool muxAudio = true;              // include the project's audio in the video
    int encoderThreads = 0;            // 0 = hardware threads - 1, clamped to [1, 16]
    // ADR-147 / §5.9: a batch render is the deliverable, so it renders at the offline tier unless
    // told otherwise. Before this existed `RenderJob` never called `setQuality` at all and a batch
    // frame came out byte-identical to an interactive Realtime one -- the offline promise was
    // stated in the tier table and not kept by the path that produces the actual output.
    std::string tier = "offline";      // preview | realtime | high | offline
    // Phases switched off for this render, comma-separated, in `--disable`'s vocabulary. Empty is
    // the ordinary deliverable and is what every real render uses.
    //
    // It is here for the same reason `tier` is (ADR-147): the offline engine builds its own
    // renderer, so a toggle set on the interactive one never reached the path that produces the
    // output. `--disable water` on a `--render` came out byte-for-byte identical to the baseline --
    // an attribution arm that cannot fail, which is worse than no arm at all, because a null result
    // from it reads as "this subsystem is innocent".
    //
    // Not a deliverable feature: a render with a pass switched off is a diagnostic, and the job
    // says so in the log rather than letting a disabled frame be mistaken for a finished one.
    std::string disablePasses;
    // Quality arms applied to this render, comma-separated, in `--quality-arm`'s vocabulary. Same
    // reason and same defect as `disablePasses`: it was applied to the interactive renderer only,
    // so a quality arm on a `--render` was a third flag that validated and then did nothing.
    std::string qualityArms;
    // ADR-521: ADR-360's particle warm-up, in frames, for THIS render. Same reason and the same
    // defect as the two fields above it, and the fourth time the same defect has been found:
    // `--particle-warmup` was applied to the interactive renderer in `Application::init` and the
    // offline engine builds its own, so a warm-up asked for on a `--render` validated, logged
    // nothing and did nothing. Measured: `--composition tests/fixtures/labs/particle-vfx-lab.scene.json
    // --range 2:2 --particle-warmup 120` produced sequence hash e52b7fefaa395bcc, byte-identical
    // to the same command with no warm-up at all, and a frame in which three of the lab's four
    // systems are empty.
    //
    // This is a property of the deliverable rather than a diagnostic: a single-frame render of a
    // continuous emitter without it is not a shot at t, it is a shot of the first 1/60th of a
    // second of a field that should have been running for minutes.
    std::uint32_t particleWarmUpFrames = 0;
    // ADR-2235: the seek path's pre-roll -- the frames before a mid-film range that give it the history a render from
    // 0 has (ADR-1932's ring, the clouds' resolve, the particles alive at the start). On by default; false (the clouds
    // converge without it, ADR-3441) is the
    // quick-preview opt-out (`--no-pre-roll`, `preRoll: false` on render.start and render.capture), recorded in the
    // job's result as skipped. A run setting, not saved with the project.
    bool preRoll = true;
    // ADR-3340: render this take (a take's folder) with its sound, `takeOffsetMs` earlier. One run's request, not
    // saved with the project. The range is then the performance's, and `endSeconds` < 0 is all of it.
    std::filesystem::path take;
    double takeOffsetMs = 0.0;
    // ADR-1119: the simulation checkpoint budget for THIS render (MB), on the renderer that produces it.
    std::uint64_t simCheckpointMb = 512;
    // ADR-186: which distance-based detail reductions this render is under. "tier" (the default)
    // takes the tier's answer -- offline lifts them all, every other tier keeps live playback's;
    // "live" keeps them whatever the tier, which is what a quick proof render wants; "unlimited"
    // lifts them at any tier.
    //
    // Not a diagnostic like the two fields above it: this is a property of the deliverable, and a
    // render with it lifted is the *better* picture rather than a broken one. The far field draws
    // real geometry instead of billboards, distant characters are posed every frame instead of at
    // 20 Hz, and nothing past 120 m stands frozen.
    // How many times the output resolution the scene is rendered at, before being resolved back down
    // (ADR-212). 1 is off and is the default, so nothing changes for a render that does not ask.
    //
    // The renderer has supported this since ADR-137 -- `QualitySettings::renderScale` clamps to
    // [0.25, 2.0] and the resolve is already written -- but nothing could reach the top half of that
    // range: `--canvas-scale` refuses anything above 1, the settings slider stops at 1, and the
    // Offline tier pins `renderScale` to 1 under a comment about taking "no resolution shortcut".
    // That comment is about not going *down*. Going up is not a shortcut, it is spending more, which
    // is the one thing an offline render is for.
    //
    // Why it matters, measured on Glowmere through `--project`: neighbour-to-neighbour chroma noise
    // is 2.80% at 1280x720, 2.19% at 1920x1080 and 1.86% at 2560x1440. The artifact is undersampling
    // of sub-pixel foliage, it gets monotonically worse as the output shrinks, and a 720p deliverable
    // had no way to buy its way out of it.
    float supersample = 1.0f;

    std::string limits = "tier";

    // ADR-2231: the camera this render looks through. Film unless asked; not written to a project's `render` block
    // (a pinned camera is a property of one request, like `--range`, not of the project).
    RenderCamera camera;
    // ADR-2206: the view this render is drawn in. Full unless a request names Draft (a fast look-see still, never a
    // final); like `camera`, a property of one request, not written to a project's `render` block.
    rendering::ViewMode view = rendering::ViewMode::Full;

    // ---- AOV export (ADR-242) ----------------------------------------------------------------
    //
    // Comma-separated, from `aovNames()`, empty by default. The renderer has always written these
    // auxiliary targets every frame and nothing outside a debug view has ever read them; this is
    // the consumer. Each requested AOV is written as its own scene-linear EXR sequence beside the
    // beauty pass, so a compositor gets `frame_000123.exr` and `frame_000123.normal.exr` together.
    //
    // A separate file per AOV rather than one multi-layer EXR, because `writeExr` writes a single
    // RGBA part and separate sequences are what a compositor reads anyway. The layered form is a
    // better file and a bigger change; it is recorded as not done rather than half-built.
    std::string aovs;

    // ---- post-stage capture (ADR-277) ----------------------------------------------------------
    //
    // A directory, empty by default. When set, every frame the job renders also writes every
    // intermediate target the post chain rendered -- `exposure`, `bloom/prefilter`, `bloom/down3`,
    // `bloom/up0`, `halation/up0`, `wide`, `composite`, `fxaa`, `sharpen` -- as its own
    // scene-linear EXR, at the resolution the chain chose, plus a `stages.json` naming them with
    // their extents and their peak and mean luminance.
    //
    // `PostProcessor::armCapture` has existed since the water-lattice investigation and nothing
    // outside a GPU test could reach it, which made "every intermediate stage should be
    // inspectable" true of the class and false of the program. This is the consumer.
    //
    // It is a diagnostic and it says so: the readback is synchronous, one blocking map per stage
    // per frame, so a sequence rendered with it on is not a sequence whose timings mean anything.
    // Use it with `--range t:t`.
    std::filesystem::path postStages;

    // Frame count for a resolved end time (endSeconds >= startSeconds); the last frame is the one
    // whose time is < end (end exclusive), at least 1.
    // This render's range, as the one type that owns the arithmetic (ADR-383). The two calls below
    // delegate to it and are kept because every existing caller and test uses them.
    [[nodiscard]] FrameRange frameRange() const;
    [[nodiscard]] std::uint64_t frameCount(double resolvedEndSeconds) const;
    // ADR-2701: the number of leading frames of the range (start..resolvedEnd) already in `dir` (a frame file is published by
    // a rename, so one that exists is whole). When some are, the settings now start at the first missing frame, keep the
    // range's numbering (`firstFrameNumber`) and `resume` is spent. Fails for a video, which cannot be appended to, and
    // when the rest of the range does not come out at the expected count.
    [[nodiscard]] Result<std::uint64_t> resumeInto(const std::filesystem::path& dir, double resolvedEndSeconds);
    [[nodiscard]] double resolvedEnd(double audioSeconds, double timelineSeconds) const;
    // Output file for frame `index` of a sequence.
    [[nodiscard]] std::filesystem::path frameFile(const std::filesystem::path& dir, std::uint64_t index) const;
    // Infers the output kind from a path's extension, keeping `fallback` when the extension says
    // nothing about it.
    //
    // A path is weak evidence and the setting is strong evidence. This used to answer PngSequence
    // for everything that was not a video -- for a directory, for an `.exr`, for the `.json` a save
    // dialog had appended -- so choosing an output file silently moved the radio button back to PNG
    // under someone who had just pressed Video.
    static RenderOutput outputForPath(const std::filesystem::path& path,
                                      RenderOutput fallback = RenderOutput::PngSequence);
    // The path a video would actually be written to: the same name with a container extension the
    // muxer understands, so a name typed without one (or with somebody else's) still names a movie.
    static std::filesystem::path withVideoExtension(const std::filesystem::path& path);
    // The default frame pattern of a sequence kind ("frame_{:06d}.png" / ".exr").
    static const char* defaultPattern(RenderOutput output);
    // Swaps a pattern that is still the other sequence kind's default for this kind's default, so
    // switching PNG <-> EXR does not leave ".png" names on EXR files.
    void normalisePattern();

    // The detail limits this render runs under, resolved against its own tier. The one place the
    // three words mean anything, so the job, the UI and a test cannot disagree about what "tier"
    // resolves to.
    [[nodiscard]] scene::DetailLimits resolvedLimits() const;

    // Every AOV this build can export, in the order `aovs` lists them for a canonical run.
    [[nodiscard]] static std::span<const std::string_view> aovNames();
    // `aovs` split and validated. An unknown name is an error rather than a skipped entry: a typo
    // that silently exports nothing is the failure this project keeps writing ADRs about.
    [[nodiscard]] Result<std::vector<std::string>> aovList() const;
    // Output file for one AOV of frame `index`: the frame pattern with ".<aov>.exr" in place of
    // its extension, so the AOV sorts beside its own beauty frame.
    [[nodiscard]] std::filesystem::path aovFile(const std::filesystem::path& dir, std::uint64_t index,
                                                std::string_view aov) const;

    [[nodiscard]] Result<void> validate() const; // sizes > 0 and even for video, fps > 0, quality range, pattern has {}
    [[nodiscard]] nlohmann::json toJson() const;
    static Result<RenderSettings> fromJson(const nlohmann::json& j); // missing fields keep defaults
};


// ---- the path tracer's half of the Render panel (ADR-366) --------------------------------------
//
// ADR-351's CPU path tracer had, until this existed, no settings in the ADR-225 sense at all.
// Samples per pixel, bounces, denoise, AOVs, the timeline second, the albedo probe, the seed and
// the thread count lived only in `Application` member fields. No project file, no scene file and no
// `AppSettings` carried a `pathtrace` key; grep found none. A person who set 512 spp, saved, and
// reopened got 32 back, because two of the eight were hard-coded at the binding site and the rest
// were struct defaults.
//
// That is ADR-350's defect exactly -- no reader AND no writer -- one subsystem along, and it is why
// this is a peer of `RenderSettings` in the project document rather than a member of it: the two
// renderers share a resolution and nothing else, and nesting one inside the other would make the
// raster job's settings validate a trace's sample count.
//
// Deliberately NOT `pathtrace::TraceSettings`. This is the authored, persisted, user-facing set;
// `TraceSettings` is the renderer's argument, carries diagnostic fields no project should record
// (`russianRouletteCompensation` is an intentionally-wrong control arm), and pulling its header in
// would drag Embree's neighbours into every translation unit that reads a project. `Application`
// translates one into the other in one place, and a test asserts the defaults of the two agree so
// the translation cannot drift silently.
struct PathTraceSettings {
    double seconds = 0.0;             // the first (or only) timeline second to trace
    // ADR-383: the range, and the reason the Render panel's tooltip no longer says "one frame, not
    // a sequence". Below zero means exactly one frame, at `seconds`, which is what every existing
    // project says and what a person asking for a look at one moment wants. A value at or above
    // `seconds` makes it a range, walked at `fps`, end exclusive -- the same arithmetic the
    // rasteriser's range uses, through the same `FrameRange`, so the two renderers cannot disagree
    // about which frames a range contains.
    double endSeconds = -1.0;
    double fps = 24.0;
    std::uint32_t samplesPerPixel = 32;
    std::uint32_t maxDepth = 3;       // surface interactions; 0 is direct lighting only
    // Determinism (ADR-351): the image is a pure function of the snapshot and these. It is
    // persisted for that reason -- a reproducible render whose seed is not written down is not
    // reproducible by anybody but the process that made it.
    std::uint64_t seed = 0x853c49e6748fea9bULL;
    unsigned threads = 0;             // 0 = hardware concurrency
    bool denoise = false;             // needs AVGEN_PATHTRACE_DENOISE; the UI greys it otherwise
    // ADR-2490: whether `denoise` was written (a project's block, a request), as against left at its default. The hybrid
    // denoises by default when the build can (`hybridDenoise`); a written `denoise: false` keeps a raw hybrid. The pure
    // path tracer's default stays off (its output is the unbiased reference).
    bool denoiseAuthored = false;
    bool writeAovs = true;            // one multi-layer EXR instead of beauty-only
    bool albedoProbe = false;         // ADR-352's diagnostic; cannot change a pixel
    // Where the EXR goes, relative to the project. Its own field rather than the raster job's,
    // because the Render panel returns before it draws that one: a trace's destination was
    // unreachable while the trace was selected, and an unset one landed in $TMPDIR without saying
    // so. Always written with an `.exr` extension.
    std::filesystem::path outputPath;

    // True when this describes more than one frame. Spelled as a question rather than left to
    // every caller to compare two doubles, because "is this a sequence" is asked in the panel, in
    // the job and in the CLI and three spellings of it is three chances to disagree.
    [[nodiscard]] bool isSequence() const { return endSeconds >= seconds; }
    // The range this traces, or a single frame's worth when it is not a sequence.
    [[nodiscard]] FrameRange frameRange() const;

    // ADR-2490: the hybrid's denoise -- `denoise` when it was written or set on, else whether this build has the
    // denoiser.
    [[nodiscard]] bool hybridDenoise() const;

    [[nodiscard]] Result<void> validate() const;
    // `denoise` is written when it is on or was authored, so a block that never named it keeps the hybrid's default
    // through a save (ADR-2490).
    [[nodiscard]] nlohmann::json toJson() const;
    static Result<PathTraceSettings> fromJson(const nlohmann::json& j); // missing fields keep defaults
};

// The one place the authored settings become the renderer's argument. Both the Render panel and
// `--pathtrace` go through it, so a field that stops being carried across fails in one place rather
// than in two that have drifted. `captureFeatures` is derived here and never authored: the denoiser
// and the AOV writer both require it and neither should be able to be switched on without it.
//
// Defined in render_settings.cpp so `pathtrace/path_tracer.hpp` stays out of every translation unit
// that merely reads a project. Declared against an incomplete type for the same reason.
[[nodiscard]] pathtrace::TraceSettings traceSettingsFrom(const PathTraceSettings& settings,
                                                         std::uint32_t width, std::uint32_t height);

// ---- ADR-3274: a render that is refused or stopped, in words its caller can act on ----

struct RenderRefusal {
    enum class Kind : std::uint8_t {
        TooLarge,     // the picture cannot be held: a texture past the device's limit, or more memory than there is
        TooHeavy,     // one pass takes too long even in its smallest piece
        Stopped,      // macOS discarded a piece of this render
        NeedsRestart, // this process may not start another render
    };
    Kind kind = Kind::TooLarge;
    std::string message; // what happened, with the asked size and the drawn one
    std::string hint;    // what to do, with a size that should work
};

// The command line's `--supersample` over the project's own: any factor given wins, 1 (off) as much as 2; unset keeps
// the project's.
void applyAskedSupersample(RenderSettings& settings, std::optional<float> asked);
// The size the renderer draws at: the asked size times the supersample (at most 2).
struct DrawnSize {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};
[[nodiscard]] DrawnSize drawnSize(const RenderSettings& settings);
// "3840x2160", or "3840x2160 (drawn at 7680x4320, supersample 2)".
[[nodiscard]] std::string describeRenderSize(const RenderSettings& settings);
// "render at 3840x2160 with the project's render supersample at 1", or "render at 1920x1080 or smaller".
[[nodiscard]] std::string suggestLighterRender(const RenderSettings& settings);
// About what the renderer's targets take per drawn pixel: the scene's five targets and depth, the post chain's and the
// temporal stage's copies.
inline constexpr double kRenderBytesPerPixel = 128.0;
// Refused before anything is drawn: past `maxTexture`, or past two fifths of `memoryBytes` (0: not known).
[[nodiscard]] std::optional<RenderRefusal> refuseRenderSize(const RenderSettings& settings, std::uint32_t maxTexture,
                                                            std::uint64_t memoryBytes);

} // namespace avgen::app
