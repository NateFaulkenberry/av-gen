#pragma once

#include "app/project_cleanup.hpp"
#include "app/updates/updates.hpp"
#include "app/interactive_resolution.hpp"

// Application settings (ADR-094, spec §7).
//
// ## Why this exists now
//
// AV Gen had no application-level settings. `RenderSettings`, `PlacementSettings` and
// `ViewportControlSettings` are per-subsystem structs that travel with a project or with a panel,
// and the editor layout is stored separately again. That was fine until something needed to be
// configured *per installation rather than per project* -- which is exactly what an AI provider
// credential is, and exactly what §7 asks for: "Credentials live in the application's existing
// global Settings, not in the AI panel."
//
// So this is the smallest thing that makes §7 possible, kept general rather than AI-shaped. It is
// a container of sections; AI is one of them.
//
// ## The storage rule that matters
//
// Section 35: conversation history belongs to a project or session; configuration belongs to global
// settings; **never mix those storage domains**. This file is the global half, and it is also where
// the "no secrets in files" rule is enforced -- AV Gen holds no credential at all (Claude Code keeps
// its own sign-in, per account folder), `claude::ClaudeSettings` has no field for one, and its
// `fromJson` refuses a document that carries one, so a settings file cannot acquire a credential even
// by hand-editing without the load failing loudly.
//
// A project file carries none of this. Opening someone else's project cannot change which account
// you use, and cannot carry a credential.

#include "ai/control_plane.hpp"
#include "app/claude_accounts.hpp"
#include "app/gemini_account.hpp"
#include "audio/input_source.hpp"
#include "core/error.hpp"
#include "ui/output_preview.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace avgen::app {

enum class AppearanceTheme : std::uint8_t { System, Dark, Light };

[[nodiscard]] const char* appearanceThemeName(AppearanceTheme theme);
[[nodiscard]] bool appearanceThemeFromName(const std::string& name, AppearanceTheme& out);

// ADR-1026: how the projection's picture meets a screen of another shape. Fit letterboxes (the whole frame, black
// bars), Fill crops (the screen full, the frame's edges lost), Stretch distorts (the existing outputs' identity).
enum class ProjectionScaling : std::uint8_t { Fit, Fill, Stretch };

[[nodiscard]] const char* projectionScalingName(ProjectionScaling scaling);
[[nodiscard]] bool projectionScalingFromName(const std::string& name, ProjectionScaling& out);

struct AppSettings {
    static constexpr const char* kFormatName = "avgen-settings";
    static constexpr int kFormatVersion = 1;

    // ---- general ----
    // How much of the canvas's pixels the world is rendered at before being shown stretched
    // (ADR-084). It lives here because it is a property of this machine and this display, not of
    // the project: the same project on a laptop and on a workstation wants different answers.
    float canvasRenderScale = 1.0f;
    // §15-§17 and ADR-1080..1085: whether the editor may lower the *scene's* quality on its own when
    // the GPU cannot hold the budget (`app::InteractiveResolution`). It is a separate lever from
    // `canvasRenderScale` on purpose: that one is a manual reduction of the *canvas target*, which
    // the person chooses and the application never overrides; the ladder moves
    // `QualitySettings::renderScale` and the effect settings, and the two compose rather than fight.
    // ADR-1080/1083: the live quality. Automatic (`nullopt`, the default) lets the controller move
    // through the ladder to hold the target below; a level pins it there, which is how a performer
    // says "this look, whatever it costs" -- and what the old "Adapt automatically" off meant (Ultra).
    // A property of this machine, like the scale above: opening someone else's project must not
    // change how you are watching yours.
    std::optional<LiveQualityLevel> liveQualityPinned;
    // ADR-1080. The frame rate the live picture is held to; the GPU budget is derived from it
    // (`liveBudget`). The performer's choice, not the display's refresh: a 120 Hz screen does not
    // mean the show wants 120 fps.
    int liveTargetFps = 60;
    // ADR-1107: pace the live loop so frames are presented at the target (a 60 target on a 120 Hz display
    // presents every second vsync) instead of as fast as the GPU allows. Live editor only; never a render.
    bool liveFrameCap = true;
    // ADR-1024, widened by ADR-1083. The lowest render scale the ladder may reach. Its own lowest is
    // 0.38 (pixel-bound scenes at Emergency); raising it is the trade the ladder cannot make for you:
    // measured on the Sonic Garden (AA-RESEARCH.md), thin geometry -- 4-5 px rings -- beads at 0.71
    // and breaks into dots at 0.5. Rungs below it keep their other reductions at this scale.
    float adaptiveCanvasFloor = kLiveScaleFloorMin;
    // ADR-1024. Edge antialiasing for the live viewport: FXAA at no less than `kLiveAntialiasFloor`,
    // or off (the scene's own `post/output/antialias` only). A render never sees it.
    bool liveAntialias = true;
    AppearanceTheme appearance = AppearanceTheme::System;
    // ADR-320/ADR-225: the Render workspace shows the frames a render is writing. Off by default --
    // it is an instrument, and an instrument is never the reason a deliverable costs more -- but a
    // person who turns it on has turned it on, and a toggle the application forgets between
    // sessions is not a setting. Here rather than in the project for the same reason
    // `canvasRenderScale` is: opening someone else's project must not change how you are watching
    // your own render.
    bool renderFramePreview = false;
    // ADR-2751: Inspect's clean view (no helpers drawn, no selecting in the picture); how a person looks, so theirs.
    bool viewportCleanView = false;
    // ADR-2360: how Create's review viewer shows results ("single", "wipe", "side", "flip"): the person's choice.
    std::string reviewViewMode = "single";
    // ADR-3379: the speaker button in the review viewer's clip bar.
    bool clipSound = true;
    // ADR-3010: the timeline's track height ("compact", "normal" or "expanded") for a project that has not chosen its
    // own. How this person likes to work, so it follows them; a project's own choice outranks it.
    std::string timelineDensity = "normal";
    // ADR-364: while an offline render or a path trace is running, stop drawing the world into the
    // viewport. On by default, because that is what a person doing a final render wants and the
    // brief asks for it as a hard requirement -- but reachable in one click, because the opposite
    // was a shipped, documented feature ("renders load the saved project; the live view keeps
    // playing") and a person iterating wants it back. Here rather than in the project for the same
    // reason `canvasRenderScale` is: it is how you work, not what the piece is.
    bool suspendViewportDuringRender = true;

    // ---- output preview (ADR-246) ----
    // The editor-local half of the output preview: which of the three view modes the canvas is in,
    // the zoom, the guides, the letterbox treatment. It lives here rather than in the project for
    // the same reason `canvasRenderScale` does -- it describes how this person is looking at the
    // piece on this machine, and opening someone else's project must not change how you are
    // looking at yours.
    //
    // The project-owned half -- the output's width, height and frame rate -- is `RenderSettings`,
    // in the project under "render", and is deliberately not duplicated here. One output
    // configuration; a second would be one that drifts.
    //
    // ADR-225: a setting the application does not keep is not a setting, which is what this block
    // and `test_output_preview_settings` are between them for. `panX`/`panY` and `fullscreen` are
    // the exceptions and are *not* written: a pan only means anything against the canvas size it
    // was made at, and a session that exits in fullscreen must not reopen with every panel closed
    // and no memory of which ones they were.
    ui::PreviewViewState preview;

    // ---- live Sonic input (ADR-1025) ----
    // The devices a person plays through on this machine, so "plug in the keyboard and it works" survives a
    // restart. Not in the project: the same live project must open on another machine with that machine's rig.
    struct LiveInput {
        std::string audioInput;     // capture device id (Core Audio UID), or a name substring; "" = none chosen yet
        std::string midiInput = "*"; // MIDI source filter: "*" every source, else a name substring
        std::vector<std::string> midiDisabled; // ADR-1704: MIDI devices switched off on this machine, by stable id
        std::string midiClockDevice; // ADR-3359: whose clock is followed, by stable id; "" = the first that sends one
        float smoothing = 1.0f;     // multiplier on the Sonic Character's time constants (0.25..4)
        // ADR-1521: the analysis sources on each device's channels, by device id: this rig's patching (a mixer's drum
        // bus on input 1) belongs to the machine, not the project. Channels are 0-based here, 1-based in the file.
        std::map<std::string, std::vector<audio::InputSource>> inputSources;
        // ...and which of its channels make the main mix (0-based; 1-based in the file). Absent = every channel.
        std::map<std::string, std::vector<std::uint32_t>> inputMain;
        // ADR-2425: the set list, the performer's own projects in play order (absolute paths). This machine's.
        std::vector<std::string> setList;
        struct Warmed {
            std::string file;
            std::int64_t project = 0;
            std::int64_t exe = 0;
        };
        std::vector<Warmed> warmed; // no longer read or added to; carried, so a file that has it keeps it
        // ADR-3062: the live quality rung each project last settled at on this machine (absolute project path -> rung),
        // where its next open starts. This machine's GPU, so not in the project.
        std::map<std::string, std::size_t> lastRung;
        // ADR-3444: what a show on a project with a song reacts to, as the person last answered (absolute project path ->
        // true: their live input, false: the song).
        std::map<std::string, bool> reactsToInput;
    } live;

    // ---- projection (ADR-1026) ----
    // The Live panel's "Start projection": which screen the clean output window goes to and how. This machine's, for
    // the reason the devices above are: the projector is plugged into this Mac, not into the project.
    struct Projection {
        std::string display;            // display name; "" = automatic (the first non-primary display, else the primary)
        std::optional<bool> fullscreen; // unset: fullscreen exactly when the chosen display is not the primary
        std::uint32_t windowWidth = 0;  // windowed size in points; 0 = automatic (the display's size; half on the primary)
        std::uint32_t windowHeight = 0;
        ProjectionScaling scaling = ProjectionScaling::Fit;
        bool showLogo = true; // ADR-3459: the AV Gen logo until the scene is ready; without it, black
    } projection;

    // ---- studio (ADR-2276) ----
    // The person's project experience: whether agents are used at all. This machine's and this person's, never a
    // project's (plan Q-N3, J3). ADR-2660: there is no projects folder; an older file's `projectsLocation` is ignored.
    struct Studio {
        // Manual-only: no agents. Create leaves the workspace bar, and a new project lands in Edit.
        bool manualOnly = false;
        // ADR-3351: Studio saves a project that has unsaved changes every few minutes.
        bool autosave = true;
        int autosaveMinutes = 5;
        // ADR-3385: Studio removes what agents made in earlier rounds and nothing uses, and how much of it stays
        // (cleanup::Level). The person's alone: no tool sets either.
        bool cleanup = true;
        cleanup::Level cleanupKeep = cleanup::Level::Balanced;
        // Where a video goes that the person gave no place of its own. Empty: `renders/` in the project.
        std::string videosFolder;
        // ADR-3418: the version that last started here, so the first start of a newer one can say so.
        std::string lastVersion;
        updates::Memory updates; // ADR-3417
    } studio;

    // ---- claude (ADR-2298; U-20, ADR-2322) ----
    // The Claude accounts: Claude Code's path, the account ids and labels, and the active one, plus the assistant's
    // model, effort and limits. Ids and labels only: each account's sign-in is Claude Code's own, in its folder under
    // the preferences directory, and the reader refuses anything token-shaped. The assistant runs on the active
    // account. The old `ai` provider section is dropped on read with a log line (no compatibility, ADR-441's rule).
    claude::ClaudeSettings claude;

    // ---- the assistant (ADR-3400) ----
    // "claude" or "gemini" once the person chose in Studio; "": not yet (gemini::firstAssistant says what then).
    std::string assistant;
    gemini::GeminiSettings gemini;

    [[nodiscard]] nlohmann::json toJson() const;
    [[nodiscard]] static Result<AppSettings> fromJson(const nlohmann::json& doc);

    // Written beside-and-renamed, so a crash mid-write cannot leave a half-file that later reads
    // as corrupt settings -- the same discipline ADR-065 applied to the inference cache.
    [[nodiscard]] Result<void> save(const std::filesystem::path& path) const;
    // A missing file is not an error: it is a first run, and the defaults are the answer.
    [[nodiscard]] static Result<AppSettings> load(const std::filesystem::path& path);

    // `<preferences>/settings.json`, beside `recent.json` and `editor-layout.json`. The directory
    // is passed in rather than looked up, because it comes from SDL and this file has to link into
    // the test binary, which has no window layer. Empty in, empty out: settings are then
    // session-only, which is the right answer for a platform with no preferences directory.
    [[nodiscard]] static std::filesystem::path pathIn(const std::filesystem::path& preferencesDir);
};

} // namespace avgen::app
