#pragma once

// The audiovisual pipeline (architecture.md): AudioPlayer -> AnalysisRunner -> SignalBus ->
// Modulator -> ParameterSet -> OrbScene -> Scene. The renderer and UI sit beside it and only
// read the Scene / parameters. Two modes (ADR-012): Live (audio device is the clock, analysis
// runs on a thread) and Offline (fixed-step clock, analysis precomputed and indexed by time).

#include "app/project_arrival.hpp"
#include "app/save_ticket.hpp"
#include "directing/evaluation.hpp"
#include "directing/plan.hpp"
#include "analysis/analysis_runner.hpp"
#include "core/project_folder.hpp"
#include "core/hash.hpp"
#include "core/project_use.hpp"
#include "app/camera_director.hpp"
#include "app/control_hub.hpp"
#include "control/live_beat.hpp"
#include "app/interactive_resolution.hpp"
#include "app/music_runtime.hpp"
#include "app/offline_worker.hpp"
#include "sonic/chord_listener.hpp"
#include "sonic/live.hpp"
#include "sonic/signal_events.hpp"
#include "sonic/sonic_runtime.hpp"
#include "app/render_settings.hpp"
#include "app/scene_states.hpp"
#include "app/transport.hpp"
#include "scene/rebuild_deferral.hpp"
#include "app/world_director.hpp"
#include "audio/audio_input.hpp"
#include "audio/feeds.hpp"
#include "audio/stem_source.hpp"
#include "analysis/stem_analysis.hpp"
#include "analysis/channel_analysis.hpp"
#include "audio/capture_backend.hpp"
#include "signals/stem_signals.hpp"
#include "analysis/analysis_track.hpp"
#include "analysis/audio_history_builder.hpp"
#include "analysis/analyzer.hpp"
#include "audio/audio_file.hpp"
#include "audio/waveform_window.hpp"
#include "audio/arrangement.hpp"
#include "audio/audio_player.hpp"
#include "audio/tempo_metadata.hpp"
#include "comp/layer_stack.hpp"
#include "core/error.hpp"
#include "core/time.hpp"
#include "music/song_answers.hpp"
#include "music/song_job.hpp"
#include "params/base_record.hpp"
#include "params/approved_list.hpp"
#include "params/creative_direction.hpp"
#include "params/modulation.hpp"
#include "params/palette.hpp"
#include "params/perform_controls.hpp"
#include "params/parameter_set.hpp"
#include "params/performance_layer.hpp"
#include "params/preset.hpp"
#include "params/run_writes.hpp"
#include "params/serialization.hpp"
#include "params/timeline.hpp"
#include "assets/asset_registry.hpp"
#include "scene/composition.hpp"
#include "scene/gltf_scene.hpp"
#include "scene/orb_scene.hpp"
#include "scene/camera.hpp"
#include "scene/post_settings.hpp"
#include "scene/route_liveness.hpp"
#include "world/effects/effect_params.hpp"
#include "world/effects/effect_stack.hpp"
#include "world/effects/effect_trigger.hpp"
#include "world/effects/history_bank.hpp"
#include "world/effects/transform_frame.hpp"
#include "scene/scene_controller.hpp"
#include "seq/director.hpp"
#include "seq/sequence.hpp"
#include "seq/timeline_groups.hpp"
#include "shaders/shader_layers.hpp"
#include "signals/audio_signals.hpp"
#include "signals/signal_bus.hpp"
#include "signals/source.hpp"

#include <mutex>
#include <atomic>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <future>
#include <functional>
#include <limits>
#include <utility>
#include <memory>
#include <optional>
#include "core/replay_control.hpp"
#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace avgen::audio {
class InputTap;
}

namespace avgen::app {

struct PreparedProject; // app/project_prepare.hpp (ADR-3072)

enum class EngineMode { Live, Offline };

// ---- ADR-2154: project revisions and the time policy ----------------------------------------------
//
// "Changed since the last save", answered by two integers rather than by serialising the project.
// Every client shares them because they live on the Engine. What bumps `project`: a successful mutating
// Session call (once, after its transaction commits), an explicit transaction's commit, and every edit
// the editor's history records (EditSystem). What does NOT: the engine's own writebacks -- entity
// positions, a world effect's parameter writeback, the defaults a rebuild re-registers -- because nothing
// here is called by them. `scene` is bumped by an authored change to the composition, which also bumps
// `project`. `savedAt` is `project` at the last save, load or new document.
//
// A revision says "something authored happened since the save", not "the next save writes different
// bytes": a value edited and then set back is dirty until the on-demand comparison
// (`Engine::compareWithSaved`) finds the documents equal and clears it. That false positive is the safe
// direction; the comparison is never run on a timer (owner decision, 2026-11-25).
struct ProjectRevisions {
    std::uint64_t project = 0;
    std::uint64_t scene = 0;
    std::uint64_t savedAt = 0;
    [[nodiscard]] bool dirty() const { return project != savedAt; }
    bool operator==(const ProjectRevisions&) const = default;
};
enum class RevisionScope : std::uint8_t { Project, Scene };

// What a comparison does with a difference the revisions did not record (they said clean).
//   Report: nothing -- the caller is told (`project.diff_saved`).
//   Adopt:  it is the person's: bump, so the project is dirty (the close gate, when the application was
//           touched since the save -- an editor write that bypassed the edit history).
//   Absorb: it is the engine's own writeback: the saved baseline moves over it (the close gate, untouched).
enum class UnrecordedChange : std::uint8_t { Report, Adopt, Absorb };

struct SavedComparison {
    bool compared = false;   // false: nothing to compare against (before the first load or save)
    bool differs = false;    // the document a save would write is not the one last saved or opened
    bool cleared = false;    // revisions said dirty and nothing differs: `savedAt = project` now
    bool unrecorded = false; // something differs while revisions said clean
    std::vector<std::string> paths; // JSON pointers of the differences (the first kMaxPaths)
    std::size_t pathCount = 0;
    double ms = 0.0;         // what the serialisation and comparison cost
    static constexpr std::size_t kMaxPaths = 64;
};

// What the world clock does (02-session-api.md section 3.4). An explicit, host-owned setting, never
// implied by the type of clock. The engine holds the PARKED setting; while the transport plays a Live
// engine reports `Running`, and an Offline engine reports `Offline` unless its host chose `Stepped`.
//   Running:        the transport plays; renderTime follows it (reported, never set).
//   StoppedFrozen:  parked; renderTime does not advance and deltaTime is 0.
//   StoppedAmbient: parked; renderTime free-runs on the wall clock (Studio's behaviour before ADR-2154,
//                   and still its default).
//   Stepped:        nothing advances until a client steps it (`Engine::stepFrames`, `transport.step`).
//   Offline:        the fixed-step clock is the authority (every render job's own engine).
enum class TimePolicy : std::uint8_t { Running, StoppedFrozen, StoppedAmbient, Stepped, Offline };
[[nodiscard]] const char* timePolicyName(TimePolicy policy);
[[nodiscard]] std::optional<TimePolicy> parseTimePolicy(std::string_view name);

// ADR-870: everything the per-frame signal pipeline carries from one frame into the next -- the
// offline analysis cursor, the last analysis frame published, the music classifier and the beat
// clock. One copyable struct, so a seek's replay can run the very same pipeline on its own copy
// (`Engine::ReplaySignals`) and hand the state it arrives with back to the live one. Both drive it
// through `Engine::consumeAnalysis` and `Engine::advanceClock`; there is no second copy of either.
struct SignalClock {
    // "No index yet": the value the phrase, section and section-timeline trackers hold before their
    // first frame, so a first frame that lands in a pickup (index -1) is not read as a change.
    static constexpr std::int64_t kNoIndex = std::numeric_limits<std::int64_t>::min();

    std::size_t analysisCursor = 0; // the next offline analysis frame to consume
    analysis::AnalysisFrame latest; // the last one published
    bool hasFrame = false;
    MusicRuntime music;             // music.* (ADR-073); its detector is history
    sonic::SonicRuntime sonic;      // sonic.*, timbre.*, notes.* (ADR-1020); the character is history
    sonic::ChordListener chord;     // chord.* (ADR-3421): what it has heard is history
    // The beat clock (ADR-896). `clockBeats` is its position, 0 at the clock's first beat. With an
    // analysed grid it is a pure function of the second (`analysis::clockBeatsAt`); live input and a
    // MIDI clock extrapolate it per render frame from the tempo (ADR-012), resynchronised whenever
    // they report a beat -- `beatCount` and `lastAnalysisBeatCount` are that extrapolation's state.
    double beatPhase = 0.0;
    std::uint32_t beatCount = 0;
    std::uint32_t lastAnalysisBeatCount = 0;
    double clockBeats = 0.0;
    bool haveClockBeats = false;
    control::LiveBeat live; // ADR-3359: the beat clock while live
    std::int64_t lastPhraseIndex = kNoIndex;
    // ADR-899: which section of the sequence's section timeline the previous frame was in (-1 = none).
    std::int64_t lastSectionIndex = kNoIndex;
    // ADR-896/898: the live frame time the whole-track overlay last reached (live playback only).
    double liveOverlaySeconds = -1.0;
};

// ADR-582: what a deliberate hand-back of the camera takes *off* the camera, kept exactly as it was
// so it can be put back. The focus schedule (`Engine::shotSpans`) is not in here, because parking
// does not touch it: effects keep following it while the director is parked.
struct ParkedDirectorsCut {
    std::vector<params::Track> tracks;          // the `directedCameraTargets()` tracks, unbound
    std::vector<scene::AimFollow> aimFollow;    // ADR-158's table
    std::vector<scene::CameraShot> cameraShots; // ADR-249's `Origin::Directed` shots
    bool continuousTake = false;                // ADR-892: the parked cut is a continuous take
    [[nodiscard]] bool empty() const {
        return tracks.empty() && aimFollow.empty() && cameraShots.empty();
    }
};

// Where the beat clock (beat.* signals, SourceContext tempo fields, the timeline's beat time)
// comes from: the audio analyzer, or an incoming MIDI clock (ADR-021 follow-up). With MidiClock
// selected but no running clock the analyzer is used; the analyzer keeps running either way.
enum class TempoSource { Analysis, MidiClock };
[[nodiscard]] const char* tempoSourceName(TempoSource source);          // "analysis" | "midi"
[[nodiscard]] std::optional<TempoSource> tempoSourceFromName(std::string_view name);

struct EngineStats {
    double analysisHopMicros = 0.0;
    std::uint64_t analysisFrames = 0;
    std::uint64_t controlReplays = 0; // ADR-1168: seeks that replayed the control layer
    double modulationMicros = 0.0;
    // Where the per-frame update's heap allocations come from, counted with the interposed
    // counters in core/phase_profiler.hpp. An idle editor that allocates hundreds of times a frame
    // is doing work it did not have to; knowing the total without knowing the source only tells
    // you that. Counts for the last frame, not an average -- an average of an allocation count
    // hides the frame that allocated ten thousand times.
    std::uint32_t allocsControl = 0;   // MIDI/OSC drain, control hub
    std::uint32_t allocsSignals = 0;   // time signals, music, timeline clock, cues, states
    std::uint32_t allocsModulation = 0; // parameter finals, timeline automation, routes
    std::uint32_t allocsController = 0; // the scene controller: composition update and rebuilds
    std::uint32_t allocsOther = 0;
};

class ContactScans;

struct SeenCopy;

struct TakeRun;
class TakePlayer;
class TakeRecorder;

class Engine {
    friend class TakeRecorder;
    friend class TakePlayer; // ADR-3337: the only way into playing a take
    friend class RehearsalInput; // ADR-3360: made-up playing, in a private copy
public:
    explicit Engine(EngineMode mode);
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    [[nodiscard]] EngineMode mode() const { return mode_; }

    // Decodes the file. Live: installs it in the player and starts the analysis thread.
    // Offline: precomputes the analysis track. Returns the decoded duration.
    [[nodiscard]] Result<double> loadAudio(const std::filesystem::path& path);

    // Replaces the scene controller with a glTF scene (parameters and routes are rebuilt).
    [[nodiscard]] Result<void> loadScene(const std::filesystem::path& path);
    // Restores the built-in orb scene.
    void loadOrbScene();
    // Scene composition (milestone 0.7): a new empty composition, a composition from a scene
    // file, saving the current composition, and node editing.
    void newComposition();
    [[nodiscard]] Result<void> loadComposition(const std::filesystem::path& path);
    // The same, with a project's record of the objects its session added to and removed from that
    // scene (ADR-330) spliced into the document before it is parsed. Only `loadProject` has such a
    // record; everything else opens a scene file as the file says it is.
    [[nodiscard]] Result<void> loadComposition(const std::filesystem::path& path, const nlohmann::json& nodeEdits);
    // The same install from a document already in memory. Exists for the assistant's transaction:
    // rolling back a created node means putting the previous composition back, and going through a
    // temporary file to do it would make a rollback depend on the disk.
    [[nodiscard]] Result<void> setCompositionJson(const nlohmann::json& document);
    // ADR-3242: the same for an undo or a redo: the modulation routes, which are not the scene's, stay with the state they
    // run in. The caller puts the parameters' values back and rebinds.
    [[nodiscard]] Result<void> rereadScene(const nlohmann::json& document);
    // ADR-3357: what the last building of the scene registered beside the scene's own parameters (the project's sources,
    // layers, live input), and how many registrations there had been by its end. One registered after that is either's.
    struct RebuildMark {
        std::unordered_set<std::string> project;
        std::uint64_t registrations = 0;
    };
    [[nodiscard]] const RebuildMark& rebuildMark() const { return rebuildMark_; }
    // After it: the next frame puts the characters where a scrub to the playhead puts them, once however often it was read.
    void settleRereadScene() { rereadUnderPlayhead_ = true; }
    // ADR-3278: a scene document kept since before a save moved the scene to another folder, with its files named from the
    // folder it is in now.
    [[nodiscard]] nlohmann::json sceneFromHistory(nlohmann::json document) const;
    [[nodiscard]] Result<void> saveComposition(const std::filesystem::path& path);
    [[nodiscard]] scene::Composition* composition() { return dynamic_cast<scene::Composition*>(controller_.get()); }
    [[nodiscard]] const scene::Composition* composition() const {
        return dynamic_cast<const scene::Composition*>(controller_.get());
    }
    // Adds a node to the current composition (converting the orb/glTF controller into one first).
    [[nodiscard]] Result<scene::CompositionNode*> addNode(scene::CompositionNode node);
    void removeNode(const std::string& name);
    [[nodiscard]] assets::AssetRegistry& assets() { return registry_; }
    [[nodiscard]] const std::filesystem::path& compositionPath() const { return compositionPath_; }
    // Loads an equirectangular HDR and installs it as the current scene's environment map.
    [[nodiscard]] Result<void> loadEnvironment(const std::filesystem::path& path);
    [[nodiscard]] const std::filesystem::path& environmentPath() const { return environmentPath_; }
    // Routes any supported file by extension: audio, .gltf/.glb, .hdr, .json (project).
    [[nodiscard]] Result<void> loadFile(const std::filesystem::path& path);

    // ---- project (milestone 0.9, ADR-019): parameters, routes, sources, presets, shaders,
    // timeline, plus the asset references (audio, scene, environment) that make a project a
    // complete session. Paths are written relative to the project file. ----
    [[nodiscard]] Result<void> saveProject(const std::filesystem::path& path);

    // A person's Save, written off the frame. `beginSave` takes what `saveProject` would write now and hands it to a
    // thread of its own; nothing says saved until `finishSave` finds the files renamed into place. Every other writer
    // and reader of the project's files finishes a pending save first.
    // Null: saved before returning (a save that does more than write: the scene moving into another folder).
    [[nodiscard]] Result<std::shared_ptr<const SaveTicket>> beginSave(const std::filesystem::path& path);
    [[nodiscard]] bool savePending() const { return pendingSave_ != nullptr; }
    [[nodiscard]] bool saveWritten() const; // the thread is done: finishSave will not wait
    void finishSave();                      // waits, then adopts or puts back; nothing to do when none is pending
    [[nodiscard]] std::shared_ptr<const SaveTicket> pendingSaveTicket() const;
    // For tests: on the writing thread, before anything is renamed; an error returned fails the save there.
    std::function<std::string()> beforeSaveRenameForTest;
    // A test's: a Live engine that loads audio takes its output by hand (audio::AudioPlayer::pull) and opens no device.
    void useSilentOutputForTest() {
        player_ = std::make_unique<audio::AudioPlayer>(audio::AudioPlayer::Output::Pulled);
    }
    // What a save records against the scene file: the live side, taken on the engine's thread. Comparing it with the file
    // (`addSceneOverlays`) needs no engine, so an autosave does that, and reads the file, on its own thread.
    struct SceneLive {
        bool present = false; // there is a composition that is not carried inline
        nlohmann::json effects, heroes, nodes, lights, cameras, staging;
    };
    static void addSceneOverlays(nlohmann::json& project, const SceneLive& live, const nlohmann::json& sceneFile);

    // ADR-3351: what an autosave writes. Built here, on the engine's thread, and turned to text and written elsewhere.
    // Nothing is adopted: the project stays unsaved, and the next save writes the scene file again.
    struct AutosaveDocument {
        std::filesystem::path target;
        nlohmann::json document;
    };
    struct AutosaveSnapshot {
        std::vector<AutosaveDocument> documents; // the scene first when it would be rewritten, then the project
        SceneLive live;                          // to be added to the project document against the scene
        // The scene file to read for that, and to check is readable. Empty: none, or compare with documents.front().
        std::filesystem::path sceneFile;
    };
    // The files a save of the open project would replace. Fails when a save could not simply replace them. Reads no file
    // that grows with the scene: the caller reads `sceneFile` off the frame.
    [[nodiscard]] Result<AutosaveSnapshot> autosaveDocuments();
    // The project as `writeProjectCopy` would write it to `at`, taken the same way.
    [[nodiscard]] AutosaveSnapshot recoveryDocument(const std::filesystem::path& at);
    // After loading a recovery copy: the session is the project `project`, with unsaved changes.
    void adoptRecovered(const std::filesystem::path& project);
    // Told just before unsaved changes are dropped on purpose (Don't Save), so that what autosave wrote can be put back.
    std::function<void()> onDiscardUnsaved;
    // Held while the project's files are written, by a save and by an autosave's thread. `writes` moves whenever the
    // session's files are read or written, so a write prepared before that is dropped.
    struct FileGuard {
        std::recursive_mutex mutex;
        std::atomic<std::uint64_t> writes{0};
    };
    [[nodiscard]] const std::shared_ptr<FileGuard>& fileGuard() const { return fileGuard_; }
    // ADR-2170: what a save writes besides the project file. A project names its scene file by reference and
    // records only the session's node set, lights, heroes, effects, cameras and staging against it, plus the
    // parameter values; a scene edited as a DOCUMENT (`document.patch`: the background, a node's material, any key)
    // has nothing in the project to carry it. So a save writes the scene document itself, through the lossless
    // writer (ADR-2151), to `<project folder>/<project stem>.scene.json`, and the project then names that file:
    //   - whenever the scene was edited since its file was read or written in a way the project cannot carry
    //     (sceneDocumentEdited);
    //   - always, for `project.save_as` (`writeScene`), so the new project owns a scene file of its own.
    // A different file already at that path is refused. An inline composition (a session
    // never saved) is already carried whole.
    // The scene file a save to `projectFile` would write (empty: none), by the rule above.
    [[nodiscard]] std::filesystem::path sceneFileForSave(const std::filesystem::path& projectFile, bool writeScene) const;
    // ADR-2170: `document.patch` reports a rebuild from a patched document. `before` is the document as it was before
    // the patch; the first report since the scene file was last read or written keeps it, so a patch that a rollback
    // undid is not an edit.
    void noteSceneDocumentEdited(const nlohmann::json& before);
    // The composition differs from what it was when it was last read from or written to its file, AND the
    // difference came through an edit the project cannot carry: the case a save must write the scene for.
    [[nodiscard]] bool sceneDocumentEdited() const;
    // ADR-3276: the scene as it is before something that may edit it, and the comparison after. What a project carries
    // for itself (parameter values, nodes added and removed, lights, heroes, effects, cameras, staging) is left out;
    // any other difference is an edit a save must write the scene for. Both are cheap once such an edit is recorded,
    // and for a scene without a file (a save carries it whole). Use SceneEditScope.
    struct SceneMark {
        bool taken = false;
        std::uint64_t projectGeneration = 0;
        std::shared_ptr<const nlohmann::json> scene;
        params::BaseRecord bases;
    };
    // `scene` is the scene as written a moment ago, when somebody has it; nothing may have been edited since.
    [[nodiscard]] SceneMark markScene(std::shared_ptr<const nlohmann::json> scene = nullptr) const;
    void noteSceneChanges(const SceneMark& before);
    // Before nodes are removed with everything under them: all a removal needs, and cheap enough for a brush stroke.
    void noteNodesRemoved(std::span<const std::string> names);
    // ADR-3276: while this lives every parameter holds the value its author gave it, whatever a scenario, a look, a cue or a
    // scene state has written as the piece plays. What the edit history measures. The parameters must not be registered
    // again while it lives.
    class AuthoredScope {
    public:
        explicit AuthoredScope(Engine& engine) {
            if (const scene::Composition* comp = engine.composition(); comp != nullptr) {
                scene_.emplace(*comp);
            }
            run_.emplace(engine.runWrites_, engine.params_);
        }
        // A cue or a scene state holds a value that is not its author's.
        [[nodiscard]] bool changed() const { return run_->changed(); }

    private:
        std::optional<scene::Composition::AuthoredValues> scene_;
        std::optional<params::RunWrites::Authored> run_;
    };
    // Around every edit of the composition that may be more than a parameter value: the session puts one around each
    // tool, a restore and the edit history around what they put back, and a panel around an edit it makes directly.
    class SceneEditScope {
    public:
        explicit SceneEditScope(Engine& engine, std::shared_ptr<const nlohmann::json> scene = nullptr)
            : engine_(engine), before_(engine.markScene(std::move(scene))) {}
        ~SceneEditScope() { engine_.noteSceneChanges(before_); }
        SceneEditScope(const SceneEditScope&) = delete;
        SceneEditScope& operator=(const SceneEditScope&) = delete;

    private:
        Engine& engine_;
        SceneMark before_;
    };
    // ADR-2171, ADR-2790, ADR-3278: `project.save_as`. The session is written as a new, self-contained project at `path`,
    // with its scene as <stem>.scene.json beside it, and goes on working there. A file the project or its scene uses from
    // its own folder is copied to the same place in the new one; a file from anywhere else goes into the new project's
    // audio/, shaders/ or assets/ folder. Everything is written into a hidden folder beside the target and the new scene
    // is opened from there first, so a failure leaves the target folder and this session exactly as they were; a file
    // that is replaced is kept until the new project is complete. A link that leads nowhere is never replaced.
    struct SaveAsOptions {
        bool overwrite = false; // a file already at a path this writes is replaced; else it is a conflict
        // False for an ordinary save that has to write the scene into another folder than its own: the files the scene
        // names stay where they are and are named from there.
        bool copyFiles = true;
        bool forSharing = false; // ADR-3413: a file that is missing is an error, and notes about files stay behind
        bool takes = true;       // the project's recordings
        // Before each file is copied: how many are done, of how many. An error stops the save.
        std::function<Result<void>(std::size_t, std::size_t)> copying;
        std::vector<std::pair<std::filesystem::path, std::filesystem::path>> copies; // further files -> relative place
        std::function<bool(const std::filesystem::path&)> canRead;  // a file it refuses stays where it is
        std::function<std::string(const std::filesystem::path&)> refusesWrite; // why a place may not be written; empty: it may
        // For tests: called after each step that changes something ("files", "session", "project"); an error is a failure
        // at that point.
        std::function<Result<void>(const char*)> checkpoint;
    };
    struct SaveAsReport {
        std::vector<std::filesystem::path> created;     // files where there was nothing
        std::vector<std::filesystem::path> overwritten; // files that replaced another
        std::vector<std::filesystem::path> copied;      // those of both that are not the project or its scene
        std::vector<std::filesystem::path> skipped;     // files `canRead` refused
        std::vector<std::filesystem::path> missing;     // files the project names that were not there before the save either
        std::vector<std::pair<std::filesystem::path, std::filesystem::path>> files; // every file it uses, from where to where
    };
    struct SaveAsFailure {
        std::string message;
        std::filesystem::path path; // the file it is about, or empty
        bool conflict = false;      // something stands where a file has to go
        bool denied = false;        // `refusesWrite` refused it
    };
    [[nodiscard]] std::expected<SaveAsReport, SaveAsFailure> saveProjectAs(const std::filesystem::path& path,
                                                                           const SaveAsOptions& options);
    // Every in-memory file reference (audio, clips, stems, environment, picture layers, sonic notes, shader layers, node assets, the
    // light rig) that `moved` answers for is pointed at the answer. Nothing is reloaded: the caller promises the bytes
    // are the same.
    void rewriteProjectFiles(const std::function<std::optional<std::filesystem::path>(const std::filesystem::path&)>& moved);

    // ---- self-contained projects (owner, 2026-12-14) ----------------------------------------------------------
    // Copies the files the project names from outside the project folder -- the music, its clips, the stems -- into
    // <project folder>/audio and points every reference at the copy. COPY, never
    // move: the original stays. A name taken by a file with the same bytes is reused; by different bytes, the copy
    // is <stem>-<n><ext>. `only` limits it to those files (absolute, or relative to the project folder); empty is
    // every one. A failure removes what this call copied.
    struct LocalizedFile {
        std::string kind;
        std::string pointer;
        std::filesystem::path from;
        std::filesystem::path to;
        bool copied = false; // false: a file with the same bytes was already there
    };
    struct LocalizeReport {
        std::vector<LocalizedFile> files;
        std::vector<std::filesystem::path> created; // the files this call wrote (for a compensation log)
        std::vector<std::filesystem::path> skipped; // outside `canRead`: left where they are, still referenced
    };
    [[nodiscard]] Result<LocalizeReport> localizeReferences(const std::vector<std::filesystem::path>& only = {},
                                                            const std::function<bool(const std::filesystem::path&)>& canRead = {},
                                                            const std::function<bool(const std::filesystem::path&)>& canWrite = {});

    // One repair AV Gen can make without a creative judgement, as `project.list_fixes` reports it. Kinds:
    //   assets_folder  the project's assets/ folder does not exist and a file should be in it: create it
    //   relink         a reference to a missing file whose file is now found in the project folder (same name, size
    //                  and hash): point the reference at it
    //   stem_offset    the stem-set check found one clear place where the stems (target "*", all of them together) or a
    //                  project's only stem line up with the mix: set the offsets
    struct ProjectFix {
        std::string id;      // kind:target, stable while the project does not change
        std::string kind;
        std::string label;   // the button
        std::string warning; // the line this repairs, as the report shows it (empty: matched by `target`)
        std::string target;  // the reference's path, or the stem's key
        std::string detail;  // what applying it does, in a sentence
    };
    [[nodiscard]] std::vector<ProjectFix> projectFixes() const;
    // Applies the fixes named by `ids` (empty: all). Returns the ids applied.
    [[nodiscard]] Result<std::vector<std::string>> applyProjectFixes(const std::vector<std::string>& ids);
    // The document `saveProject` would write for `path`, without writing it. Split out so the
    // unsaved-changes comparison below is the *same function* the save is -- a second serialiser
    // written "to match" is the shape of defect this codebase keeps finding (ADR-440).
    [[nodiscard]] nlohmann::json projectDocument(const std::filesystem::path& path);
    // Writes the document `saveProject` would write for `path` to `path`, WITHOUT adopting it: the
    // session's project path, its unsaved-changes baseline and its dirty state are untouched.
    //
    // For anything that must read the session as it is now -- a render, a preview, the Director's
    // dry run -- without saving over the person's file. A render used to do exactly that: it called
    // `saveProject(projectPath())`, which wrote every unsaved edit into their project and cleared the
    // "unsaved changes" prompt that would have let them decline (Director program 0.4). Relative
    // asset paths are made relative to `path`, so the copy loads from wherever it is written.
    [[nodiscard]] Result<void> writeProjectCopy(const std::filesystem::path& path);
    // ADR-3356: the project as a document, taken here for a worker to finish (the scene's overlays against its file, then
    // the text); the same text `writeProjectCopy` writes. `recoveryDocument(at)` is what the host thread takes.
    [[nodiscard]] static std::string snapshotText(AutosaveSnapshot snapshot);
    // ADR-3356: the one worker that looks at private copies of this project off the thread that draws.
    [[nodiscard]] OfflineWorker& offlineWorker() { return *offlineWorker_; }
    // ADR-3356: told every frame whether a show runs: the kept engine (about 1.6 GB on a big project) is let go of then.
    void noteShowState(bool active) {
        if (active) {
            offlineWorker_->release();
        }
    }
    // ADR-3233: the latest scan of what touches what in this project (app/contact_scan.hpp).
    [[nodiscard]] const std::shared_ptr<ContactScans>& contactScans() const { return contactScans_; }
    // Restores the assets first (a missing one is a warning, see projectWarnings()), then the
    // rest. Fails only when the document itself is invalid.
    [[nodiscard]] Result<void> loadProject(const std::filesystem::path& path);
    // ADR-3072: what a background open prepared (app/project_prepare.hpp) -- the scene's assets and the song's decoded
    // files -- taken into this engine's caches just before `loadProject`, which then finds them instead of loading
    // them again. Changes nothing the engine shows: it only fills caches the load reads.
    void adoptPrepared(PreparedProject&& prepared);
    // Whether this engine may open live control sources (OSC, MIDI) when a project's control map
    // asks for them. ADR-2133: off until something turns it on -- the interactive editor does
    // (`liveControlFor`, cli_batch.hpp); a render, a trace, a capture, an `--ai-script` run never do.
    void setLiveControl(bool enabled) { controlHub_.setLiveIo(enabled); }

    // ADR-3276: the parameters that hold what a cue or a state wrote and not what the author set, as {path: the author's};
    // and the same put back over the values of then, so a rollback in the middle of a cue still knows which is which.
    // What held MIDI keys have written over, so a save and the history leave it out (ADR-3320).
    [[nodiscard]] params::RunWrites& keyWrites() { return runWrites_; }
    // ---- playing while an agent works (ADR-3342) ----
    // While one does, MIDI and OSC write the performance layer and not the project. "Works": Studio's task holds the
    // writer, an agent's session has a transaction open, or it called a tool within the quiet time.
    void setAgentWriter(bool held);
    void setAgentTransaction(bool open);
    void noteAgentCall();
    void setAgentQuietSeconds(double seconds) { agentQuietSeconds_ = seconds; }
    void servicePlayingApart(); // once a frame, before live control
    [[nodiscard]] bool playingApart() const { return performance_.active(); }
    // Apart, and something is held or moved now: what is evaluated here is not what the project holds. Past messages
    // and a live input in silence are not that.
    [[nodiscard]] bool playingHeard() const;
    // A person's own read: what they play is theirs to see, so nothing is held back from it and it never waits for
    // the copy. Set by the session around the call.
    void setPersonReading(bool on) { personReading_ = on; }
    [[nodiscard]] bool personReading() const { return personReading_; }
    // What an agent may look at: this engine, or while live playing is heard, a second evaluation of the project as it
    // stands, with no live input (kept for a couple of seconds, or until the project changes).
    [[nodiscard]] Engine& seenByAgent();
    // The copy is built on a worker, never on this thread (app/seen_copy.hpp). When it is not ready, seenByAgent starts
    // it, throws, and leaves here what to wait for, away from this thread (api::Session does).
    [[nodiscard]] std::optional<std::shared_future<void>> takeSeenPending();
    // A call that waited runs again with what `seenCopiesStarted` was when it first asked: a copy made since will do.
    [[nodiscard]] std::uint64_t seenCopiesStarted() const;
    void setSeenOwed(std::optional<std::uint64_t> since) { seenOwedSince_ = since; }
    // Project loads started on the calling thread, ever: what a frame thread paid for.
    [[nodiscard]] static std::uint64_t projectLoadsOnThisThread();
    [[nodiscard]] params::PerformanceLayer& performance() { return performance_; }
    [[nodiscard]] const params::PerformanceLayer& performance() const { return performance_; }
    // Scene switches, app actions and the like that were played meanwhile and not performed.
    void noteHeldBack() { ++heldBack_; }
    [[nodiscard]] std::size_t heldBack() const { return heldBack_; }
    // What the last time apart left behind; `count` moves each time one ends.
    struct PlayedApart {
        std::uint64_t count = 0;
        params::PerformanceLayer::Result result;
    };
    [[nodiscard]] const PlayedApart& playedApart() const { return playedApart_; }
    [[nodiscard]] nlohmann::json heldByThePiece() const { return runWrites_.held(params_); }
    void setHeldByThePiece(const nlohmann::json& held) { runWrites_.setHeld(held, params_); }
    // ---- ADR-2132: what a save compares against ----
    // The basis `projectDocument` writes the `parameters` block under (params::ParameterBasis): each parameter's value
    // when the document was opened, the paths the loaded document named, and the ones this build did not register.
    [[nodiscard]] const params::ParameterBasis& parameterBasis() const { return parameterBasis_; }
    // ADR-3242: gives every parameter registered since the document opened the origin its default is now. Before an edit that
    // may register it again, which makes the live value the default and would hide that somebody set it.
    void pinParameterOrigins();
    // Paths the loaded document names whose value is exactly the scene's (their origin): what an earlier build's
    // save-everything wrote. Kept by every save -- a file is never silently made into a different project -- and
    // reported once at load; `dropPinnedOverrides` (the `--drop-pinned-overrides` flag) is the explicit cleanup.
    struct PinnedOverrides {
        std::vector<std::string> paths;
    };
    [[nodiscard]] PinnedOverrides pinnedOverrides() const;
    // Forgets those paths, so the next save writes them only if they have since changed. Returns the count.
    std::size_t dropPinnedOverrides();
    // Reported at load only from this many on: a hand-written project names a few scene values on purpose, a
    // save-everything one names hundreds.
    static constexpr std::size_t kPinnedOverridesReported = 16;
    // Whether `key` is a top-level project key this build reads or writes (anything else is kept verbatim).
    [[nodiscard]] static bool isProjectKey(std::string_view key);
    // ADR-2152: that list itself, in the style of `scene::sceneFileKeys()`, for the generated project schema.
    [[nodiscard]] static std::span<const std::string_view> projectFileKeys();
    [[nodiscard]] const std::filesystem::path& projectPath() const { return projectPath_; }
    [[nodiscard]] const std::vector<std::string>& projectWarnings() const { return projectWarnings_; }
    // Why the scene the last project names did not load, or empty. Also one of projectWarnings(), but
    // it is not a warning like the others: the world is gone and the orb stands in for it, so the
    // application reports it on its own rather than as the first of a count (QA pass, 2026-09-28).
    [[nodiscard]] const std::string& projectSceneError() const { return projectSceneError_; }
    // ADR-1288: the same fact as a failure, for every caller that must not proceed without the project's own
    // world -- an offline render, a queue job, a headless run. The editor still opens a project whose scene
    // failed (it says so in the status bar and lets the author fix it); nothing that writes frames does.
    [[nodiscard]] Result<void> requireProjectScene() const;
    // ADR-2164: a reference the open project names that did not resolve when it was opened -- the file is missing,
    // or it is there and its loader refused it. Each one is kept as the document had it and written back unchanged
    // by every save (never replaced with the orb, never dropped), until the session puts something else in its
    // place: a scene, audio or environment loaded, a clip, stem or shader layer replaced. `kind` is one of scene,
    // audio, audioClip, environment, stem, shader; `pointer` is its JSON pointer in the project document; `path` is
    // the path as the document wrote it.
    struct UnresolvedReference {
        std::string kind;
        std::string pointer;
        std::string path;
        std::string reason;
    };
    [[nodiscard]] std::vector<UnresolvedReference> unresolvedReferences() const;
    // ADR-3500: whether the open project came from someone else, and what of it was left out or turned off for that.
    // Empty for the person's own. `kind` is file, shader or sending, and in a show "waiting", a shader that is tried when it
    // is over; `name` is what a person calls it.
    struct LeftOut {
        std::string kind;
        std::string name;
        std::string detail; // the file's whole path; why the shader was refused
        std::string file;   // the file's or the shader's whole path
    };
    [[nodiscard]] bool arrivedFromElsewhere() const { return arrival_ != nullptr; }
    [[nodiscard]] std::vector<LeftOut> leftOut(bool inShow = false) const;
    // ADR-3500: a shader that came with the project and passed the check is installed but not drawn until `trial` has run it
    // briefly (rendering::probeShaderLayer; a test gives its own) and found nothing: it returns why not, or nothing. Once
    // per shader. On the thread that owns the GPU, and never in a show. At most `most` of them in one call, in the order
    // they are drawn in: a window does one a frame, so that it answers in between.
    using ShaderTrial = std::function<std::string(const shaders::ShaderLayer&)>;
    [[nodiscard]] std::size_t untriedShaders() const;
    void tryShaders(const ShaderTrial& trial, std::size_t most = static_cast<std::size_t>(-1));
    // The person said yes to all of one `kind`: remembered on this Mac, and put in place with the session's unsaved changes kept
    // (read back through `scratch`, as `reloadCurrentProject` does). Never from a tool.
    [[nodiscard]] Result<void> allowLeftOut(const std::string& kind, const std::filesystem::path& scratch);
    // ADR-2208: every file the project uses now, by where its reference sits in the project document: the audio,
    // the clips, the stems, the environment map and the shader layers. Read from the live state, so it is current
    // after an import as well as after a load. The scene document is a document, not a reference, and is not listed.
    struct FileReference {
        std::string kind;
        std::string pointer;
        std::filesystem::path file;
    };
    [[nodiscard]] std::vector<FileReference> fileReferences() const;

    // ---- route and parameter liveness (ADR-902) ------------------------------------------------
    // What the liveness rules read about this engine's project -- its bus, parameters, sources,
    // scene, effects, shot spans, track and render rate -- borrowed, valid until the next edit.
    [[nodiscard]] scene::LivenessInputs livenessInputs() const;
    // Every route, timeline track, effect default route and effect with its verdict (the report
    // `avgen --audit-routes` writes; `scene::routeAuditToJson`).
    [[nodiscard]] scene::RouteAudit auditRoutes() const;

    // ---- unsaved changes (ADR-440, ADR-2154) ----------------------------------------------------
    //
    // The per-frame answer is `revisions().dirty()`: two integers (see ProjectRevisions above). The
    // ADR-440 comparison -- serialise the project and compare it with the serialisation taken when it
    // was last opened or saved -- is kept, but only ON DEMAND (`compareWithSaved`): at Close and Quit,
    // and when a client asks (`project.diff_saved`). It costs a full serialisation: 31 ms on
    // `glowmere-valley-2-multicam.json`, 185 ms on Neon Dreams' 22 MB.
    [[nodiscard]] const ProjectRevisions& revisions() const { return revisions_; }
    // An authored change made outside the edit history (a Session call). A fresh value, never one a
    // restore could have produced, and it invalidates what the edit history knows about its states.
    void bumpProjectRevision(RevisionScope scope = RevisionScope::Project);
    // The edit history's own bump (EditSystem): the same, without invalidating its states. Returns the
    // new `project` value.
    std::uint64_t bumpProjectRevisionFromHistory(RevisionScope scope);
    // ---- editor writes the edit history does not record (ADR-2154) ----
    // The panels whose controls write a parameter base directly -- the Parameters panel and the World
    // panel's rows (`ui::drawParameterValue`), the Environment, Lights and Live panels, the World panel's
    // echo, macro and director rows, the Parameters panel's fix and reset items -- write through these,
    // so an authored write bumps the project revision (the title's dot) even though it has no undo. A
    // bump made here is outside the history, so it also drops what the history remembers about its
    // states (`unrecordedEpoch`). Never for the engine's own writebacks.
    void noteAuthoredWriteWithoutUndo(RevisionScope scope = RevisionScope::Project);
    // Writes one base component and, when it changed, notes the write. Returns whether it changed.
    bool setAuthoredBaseWithoutUndo(params::IParameter& param, std::size_t component, float value);
    // `resetToDefault`, noted when it changed anything.
    void resetAuthoredToDefaultWithoutUndo(params::IParameter& param);
    // EditSystem: undo or redo landed on a history state whose revision it recorded. `sceneChanged`
    // moves `scene` too (the composition changed back, which is still a change to it).
    void setProjectRevision(std::uint64_t project, bool sceneChanged);
    // Edits made inside an open transaction. The revision moves once for the whole of it (ADR-2154), which says
    // "unsaved" and not "changed since": the autosaver needs the second (ADR-3351). Only ever grows.
    void noteTransactionEdit() { ++transactionEdits_; }
    [[nodiscard]] std::uint64_t transactionEdits() const { return transactionEdits_; }
    // A rollback: the counters recorded at its begin.
    void restoreProjectRevisions(const ProjectRevisions& revisions) { revisions_ = revisions; }
    // Moves on every bump made outside the edit history and on every new document: the edit history's
    // recorded state revisions are valid only while this has not moved.
    [[nodiscard]] std::uint64_t unrecordedEpoch() const { return unrecordedEpoch_; }
    // The on-demand comparison. With nothing differing it clears a dirty that was a false positive (an
    // edit set back). `unrecorded` says what to do with a difference the revisions did not record.
    SavedComparison compareWithSaved(UnrecordedChange unrecorded = UnrecordedChange::Report);
    // What a close asks: one comparison (`Adopt` when the application was touched since the save,
    // `Absorb` when not -- ADR-440's attribution), then `revisions().dirty()`.
    [[nodiscard]] bool projectDirtyOnDemand(bool touchedSinceSave);
    // "What is in memory is what is stored." Called by `saveProject` and at the end of a load; also
    // the hook for anything else that makes the two agree. Takes the comparison baseline and sets
    // `savedAt = project`.
    void markProjectSaved();
    // ADR-3070: hashes the project's audio files (the song or its clips, the stems) on worker threads while the rest
    // of the load runs, into the same path/size/mtime cache the document reads (ADR-1981); `markProjectSaved` waits
    // for them, so the saved baseline is the one a serial hash would have built.
    void warmAssetHashes(const std::vector<std::filesystem::path>& files);
    void awaitAssetHashes();

    // ---- the time policy (ADR-2154) --------------------------------------------------------------
    // The parked setting the host chose. Live engines start at StoppedAmbient, Offline ones at Offline.
    [[nodiscard]] TimePolicy timePolicy() const { return timePolicy_; }
    // What governs time right now: Running while a Live engine's transport plays under a Stopped*
    // setting, otherwise the setting.
    [[nodiscard]] TimePolicy effectiveTimePolicy() const;
    // The host's choice. Running is not a setting (it is what playing is) and Offline belongs to an
    // Offline engine; the Session refuses what the host does not offer before this is reached.
    [[nodiscard]] Result<void> setTimePolicy(TimePolicy policy);
    // Stepped: advances `frames` frames at `fps` by PLAYING -- the same update path as a running
    // frame, deltaTime 1/fps each -- not by seeking. renderTime moves by exactly frames/fps. On an
    // Offline engine the transport follows renderTime; on a Live one the transport advances when it is
    // playing and stays parked otherwise. Fails unless the policy is Stepped.
    [[nodiscard]] Result<FrameTime> stepFrames(int frames, double fps);
    // ADR-2179: on a host whose time does not run frames by itself (the Stepped and Offline policies: avgen serve,
    // avgen call), what a frame derives -- the camera the scene is drawn from, the published analysis frame, the
    // routes' outputs -- is what the last frame left, so a read after an edit reports the state before it. `settle`
    // evaluates the current instant once more with no time passing (dt 0: nothing moves, no envelope advances),
    // when something was authored since the last frame or none has run. A no-op under every other policy (a host
    // that draws frames keeps it current itself).
    void settle();
    // renderTime as the last tick or step left it.
    [[nodiscard]] double lastRenderTime() const { return lastRenderTime_; }

    // ---- what a load is doing while it does it (the brief's section 5) -------------------------
    //
    // Opening a project is one synchronous call that can hold the main thread for seconds: the
    // scene's first flatten alone is about 620 ms on a real world (docs/application-performance.md
    // section 14), and the audio is decoded and mixed on the same thread before it. During that the
    // window does not redraw, which is indistinguishable from a crash.
    //
    // It is not moved to a worker, and that is deliberate rather than unfinished. The composition
    // is not thread-safe, the environment map's prefilter is GPU work and all GPU work in this
    // application is the main thread's, and the parameter set is being torn down and rebuilt
    // underneath everything that reads it. ADR-084 already rejected threading a much smaller piece
    // of this for the same reasons.
    //
    // What can be fixed without any of that risk is the *silence*. The loader says which stage it
    // is in as it enters it, and the editor shows that; the freeze is the same length and it stops
    // being a mystery. `index`/`count` are a position in a list of stages that is known up front --
    // a countable fact, not an estimate of time remaining, which ADR-064 is clear nobody should
    // invent.
    struct LoadStage {
        std::string_view name;
        int index = 0;
        int count = 1;
    };
    using LoadReporter = std::function<void(const LoadStage&)>;
    // Set by the live editor. Never set offline: `runHeadless` has no window to report to, and a
    // reporter that logged would put a wall clock into a deterministic path's output.
    void setLoadReporter(LoadReporter reporter) { loadReporter_ = std::move(reporter); }
    // Per-stage wall-clock of the last `loadProject`, in the order the stages ran. For the
    // measurement in docs/application-performance.md; empty until a project has been opened.
    [[nodiscard]] const std::vector<std::pair<std::string, double>>& lastLoadTimings() const {
        return loadTimings_;
    }
    // Parameter paths that a timeline cue's preset will overwrite, measured at load against the
    // values the scene file and the project put in effect (ADR-018). Sorted, deduplicated across
    // cues, empty when nothing is contested. Not a load fault -- a cue is *meant* to take a value
    // over -- but the thing an author needs told when a scene-file edit appears to do nothing.
    [[nodiscard]] const std::vector<std::string>& cuePresetOverrides() const { return cuePresetOverrides_; }
    void clearProjectPath() { setProjectPath({}); }
    // ADR-3414: whether the open project's folder was renamed, moved or deleted since it was opened. Nothing may then be
    // written under its old name.
    [[nodiscard]] bool projectGone() const;
    // Where that folder is now; empty when it is not gone, or was deleted.
    [[nodiscard]] std::filesystem::path projectMovedTo() const;
    [[nodiscard]] std::string projectGoneMessage() const;
    // Refused when `target` is in the project's folder and that folder is gone.
    [[nodiscard]] Result<void> mayWriteInProject(const std::filesystem::path& target) const;
    // The session's files under the folder's new name, so that they are found. What is returned goes back; it is empty when
    // there was nothing to follow.
    [[nodiscard]] std::function<void()> followMovedProject();
    // ADR-3414: the open project was renamed or moved, and is certainly the same one: the session works in its new place
    // from here on. Nothing when it did not move, is in the Trash, or its old name is another item's now.
    [[nodiscard]] std::optional<FolderMove> followRename();
    // What followRename would follow now.
    [[nodiscard]] std::optional<FolderMove> renamePending() const;
    // Every one followed so far, oldest first.
    [[nodiscard]] const std::vector<FolderMove>& followedRenames() const { return followedRenames_; }
    // Why that waits ("the render ends"), for what is said meanwhile; empty when it does not.
    void setFollowsWhen(std::string when) { followsWhen_ = std::move(when); }
    // Resets everything but the audio: orb scene, no sources/presets/timeline/shaders/environment,
    // default post settings, no project path.
    void newProject();
    // Every file the current session references (audio, environment, scene files and their
    // assets recursively, shader layers), absolute, without duplicates.
    [[nodiscard]] std::vector<std::filesystem::path> referencedFiles() const;
    // ---- the 2D composition (ADR-083) ----
    // The layer stack drawn over the finished 3D frame. Every layer property is a parameter in
    // params(), registered before the timeline binds, so layers keyframe on the *same* timeline as
    // the scene and the camera and modulate from the *same* signal routes. Saved with the project
    // under "composition"; a project written before this existed simply has none.
    [[nodiscard]] comp::LayerStack& layers() { return layers_; }
    [[nodiscard]] const comp::LayerStack& layers() const { return layers_; }
    // Adding and removing go through the engine rather than the stack because a layer's parameters
    // have to enter and leave the parameter set with it, and the timeline has to re-bind.
    comp::TextLayer& addTextLayer(std::string text, double startSeconds = 0.0, double endSeconds = 0.0);
    comp::ShapeLayer& addShapeLayer(comp::ShapeKind shape);
    // ADR-3410: a PNG or JPEG as a layer. A file from outside the project is copied into it (assets/textures) first; while
    // the project has no folder it is used where it is, and Save As brings it along. Refused when it does not decode.
    Result<comp::PictureLayer*> addPictureLayer(const std::filesystem::path& file);
    // The same for a layer that is there: everything else about it stays.
    Result<void> setLayerPicture(std::uint32_t id, const std::filesystem::path& file);
    bool removeLayer(std::uint32_t id);
    comp::Layer* duplicateLayer(std::uint32_t id);
    // Re-registers every layer's parameters (after an edit that changed which exist) and re-binds.
    void refreshLayerParameters();

    // ---- multiple cameras (ADR-245) --------------------------------------------------------------
    //
    // The camera collection lives on the `scene::Composition` (it is world content, and a shot names
    // a camera by an id that only means something inside the scene it was composed for). These two
    // calls are the engine's part: re-registering a changed collection's parameters so the timeline
    // can bind onto them, and publishing which camera is live.
    //
    // **`activeCamera()` is the one published answer to "which camera is on screen".** Nothing else
    // in the engine decides it and nothing else should be asked. The camera's *pose* is, as it has
    // always been, `Scene::camera`; this says which camera that pose belongs to and why, which is
    // what an overlay, a sequencer lane or an output preview needs and what the pose cannot answer.
    // A session with no composition reports the main camera, default reason -- which is the truth.
    [[nodiscard]] scene::ActiveCameraState activeCamera() const;
    // Replaces the composition's camera collection, re-registers `cameras/<slug>/*` and re-binds the
    // timeline. Refuses an invalid collection whole and changes nothing on a refusal.
    [[nodiscard]] Result<void> setCameraDirection(scene::CameraDirection direction);
    // ADR-2231: look through `camera` for the rest of this engine's life -- a render job's, a headless run's or a lab
    // case's. Named pins one authored camera (by display name, else by slug) through the composition's viewport view
    // (`ViewportCamera::Through`), so it holds the frame whatever the director does and still moves if it is keyed or
    // follows something; Pose pins a fixed eye and aim (`ViewportCamera::Editor`); Film restores the director's answer.
    // Refused, changing nothing, when there is no composition or the name matches no camera -- and the error lists
    // the names that exist, because "camera not found" is half an answer.
    // ADR-2770: a Move is evaluated every frame (at the start of `update`) at `time - rangeStartSeconds` of a range
    // `rangeDurationSeconds` long and set as the editor viewpoint, so it needs those two; the other kinds ignore them.
    [[nodiscard]] Result<void> pinCamera(const RenderCamera& camera, double rangeStartSeconds = 0.0,
                                         double rangeDurationSeconds = 0.0);
    // Every camera's display name, the main camera first. Empty without a composition.
    [[nodiscard]] std::vector<std::string> cameraNames() const;

    // ---- the cinematic sequence (ADR-089) ----
    // The timed performance: shots, scene slots, actors, overlay cues, markers. Held by value
    // because it is a value; installing it is what turns it into timeline tracks and layers.
    //
    // Nothing here runs per frame except `applyAnimation` inside `update()`, which is a handful of
    // string compares per actor. A sequence that is installed costs what its tracks cost.
    [[nodiscard]] const seq::Sequence& sequence() const { return sequence_; }
    // Non-const for editing. Edit, then call `installSequence()`; the two are separate because a
    // bake is a moment and an editor drags a shot handle sixty times a second.
    [[nodiscard]] seq::Sequence& sequence() { return sequence_; }
    // Is there a sequence worth writing to the project file?
    //
    // **This decides whether the whole `sequence` block is saved, so anything missing from it is
    // data a save silently destroys.** It tested shots, actors and overlays, which was already
    // incomplete and became load-bearing the day Song Mode stopped writing shots: a piece with ten
    // sections and seven performer rules but no shots answered *false*, and one Save later the
    // sections, the rules, the shot language and the analyzed structure were gone from the file.
    //
    // So the question is asked the other way round -- not "does it have the three things somebody
    // listed once", but "is it still the empty sequence a new project starts with". Everything a
    // `seq::Sequence` can carry is named here, and a field added to that struct without being added
    // here is a field that will not survive a round trip.
    [[nodiscard]] bool hasSequence() const {
        return !sequence_.shots.empty() || !sequence_.actors.empty() ||
               !sequence_.overlays.empty() || !sequence_.scenes.empty() ||
               !sequence_.markers.empty() || !sequence_.events.empty() ||
               !sequence_.tracks.empty() || !sequence_.sectionTimeline.sections.empty() ||
               !sequence_.sectionPerformance.entries.empty() ||
               !sequence_.structure.sections.empty() ||
               sequence_.shotLanguage.customized();
    }
    // Replaces the sequence and installs it.
    [[nodiscard]] Result<seq::InstallReport> setSequence(seq::Sequence sequence);
    // Bakes the current sequence onto the timeline, realises its overlay cues as layers and binds.
    // Idempotent: every track and layer the previous install owned is replaced, never stacked.
    [[nodiscard]] Result<seq::InstallReport> installSequence();
    // Removes every track and layer the sequence owns, and forgets the sequence.
    void clearSequence();
    // What the last install did, for the editor to show.
    [[nodiscard]] const seq::InstallReport& sequenceReport() const { return sequenceReport_; }
    // ADR-2900: moves every time the sequence is installed or cleared, so a view of it (the timeline's rows) can cache
    // what it derived and know when to throw it away. An in-place edit is installed at the end of its frame.
    [[nodiscard]] std::uint64_t sequenceRevision() const { return sequenceRevision_; }
    // Parameter paths the installed sequence owns. Anything else on the timeline is the author's.
    [[nodiscard]] const std::vector<std::string>& sequenceTargets() const { return sequenceTargets_; }

    // ---- cinematic events (ADR-098) ----
    //
    // Most of a sequence's events are not here: they stopped being events at bake and are now keys
    // on the timeline above. What is here is the two tiers a track cannot carry -- an imperative
    // action at a known time, and a trigger only a running world can supply.
    //
    // The engine advances the scheduled tier from the timeline clock once per frame and drains
    // whatever fired into `firedEvents()`, which is therefore this frame's list and no longer. It
    // does not *apply* them: an EntityAction belongs to the action system and a Notify belongs to
    // the host, and the engine inventing an interpretation for either would be the second event
    // system this design exists to avoid.
    [[nodiscard]] seq::EventDispatcher& sequenceEvents() { return sequenceEvents_; }
    [[nodiscard]] const seq::EventDispatcher& sequenceEvents() const { return sequenceEvents_; }
    // What fired during the most recent `update()`, in (time, priority, declaration) order.
    [[nodiscard]] std::span<const seq::FiredEvent> firedEvents() const { return firedEvents_; }


    // ---- built-in post-processing ----
    [[nodiscard]] scene::PostSettings& post() { return post_; }
    [[nodiscard]] const scene::PostSettings& post() const { return post_; }

    // ---- physical camera (ADR-037): lens, exposure and focus tracking ----
    // Registered as "camera/lens/*", "camera/exposure/*" and "camera/focus/*"; applied to
    // Scene::camera after the controller has placed it, so any scene picks them up. The lens only
    // drives the field of view when `camera/lens/useExplicitFov` is turned off, so every scene
    // authored before ADR-037 renders exactly as it did.
    [[nodiscard]] scene::LensSettings& lens() { return lens_; }
    [[nodiscard]] const scene::LensSettings& lens() const { return lens_; }
    [[nodiscard]] scene::ExposureSettings& exposure() { return exposure_; }
    [[nodiscard]] const scene::ExposureSettings& exposure() const { return exposure_; }
    [[nodiscard]] scene::FocusSettings& focus() { return focus_; }
    [[nodiscard]] const scene::FocusSettings& focus() const { return focus_; }
    // The focus distance the tracker has reached this frame (metres).
    [[nodiscard]] float trackedFocusDistance() const { return focusState_.distance; }
    // Re-seeds focus tracking and the auto-exposure meter. Call on a scene swap or a seek so an
    // offline render starts from the same state a live one does.
    void resetCameraState();

    // ---- user shader layers ----
    [[nodiscard]] shaders::ShaderLayerSet& shaderLayers() { return shaderLayers_; }
    [[nodiscard]] const shaders::ShaderLayerSet& shaderLayers() const { return shaderLayers_; }
    [[nodiscard]] Result<std::uint32_t> addShaderLayer(const std::filesystem::path& path, shaders::LayerStage stage);
    void removeShaderLayer(std::uint32_t id);

    // ---- modulation sources and presets ----
    [[nodiscard]] signals::SourceRack& sources() { return sources_; }
    [[nodiscard]] params::PresetBank& presets() { return presets_; }
    // Adds a source of the given kind with a unique name derived from `baseName`; attaches and
    // re-binds. Returns the source.
    signals::Source& addSource(const std::string& kind, const std::string& baseName);
    void removeSource(const std::string& kind, const std::string& name);
    // Rebinds routes after routes/sources/parameters changed (UI edits).
    void rebind();
    // Preset helpers: capture the current base values, apply one, or morph between two.
    params::Preset& storePreset(const std::string& name);
    [[nodiscard]] bool recallPreset(const std::string& name);
    void morphPresets(const std::string& a, const std::string& b, float t);

    // ---- scene states and world macros (ADR-031) ----
    [[nodiscard]] StateMachine& states() { return states_; }
    [[nodiscard]] const StateMachine& states() const { return states_; }
    // Starts a transition to the named state (false when unknown). Instant skips the morph.
    bool goToState(const std::string& name, bool instant = false);
    // ---- art direction (ADR-041) ----
    // Installing a director replaces the world macros it owns with the knobs it declares; a look
    // is an ordinary parameter snapshot restricted to visual prefixes.
    [[nodiscard]] const WorldDirector& director() const { return director_; }
    void setDirector(WorldDirector director);
    void clearDirector();
    [[nodiscard]] const std::vector<LookPreset>& looks() const { return looks_; }
    void setLooks(std::vector<LookPreset> looks) { looks_ = std::move(looks); }
    LookApplyResult applyLookByName(const std::string& name);

    [[nodiscard]] std::vector<WorldMacro>& worldMacros() { return worldMacros_; }
    [[nodiscard]] const std::vector<WorldMacro>& worldMacros() const { return worldMacros_; }
    // Adds/replaces a world macro: ensures its knob exists on the macro source and regenerates
    // its routes. Removal drops the routes too.
    void setWorldMacro(WorldMacro macro);
    bool removeWorldMacro(const std::string& name);

    // ---- live control (milestone 1.1, ADR-021) ----
    [[nodiscard]] ControlHub& control() { return controlHub_; }
    [[nodiscard]] const ControlHub& control() const { return controlHub_; }
    // The always-present "control" source (control.<channel> signals).
    [[nodiscard]] signals::ControlSource& controlSource();
    // Live audio input instead of a file: opens the capture device (substring match, "" =
    // default) and runs the analysis on it. Live mode only. stopAudioInput() returns to the
    // player (silent until a file is loaded).
    [[nodiscard]] Result<void> useAudioInput(const std::string& deviceName = "");
    void stopAudioInput();
    [[nodiscard]] bool hasLiveInput() const { return input_ != nullptr; }
    [[nodiscard]] audio::AudioInput* audioInput() { return input_.get(); }
    [[nodiscard]] const audio::AudioInput* audioInput() const { return input_.get(); }
    // ADR-3335: the take being recorded from this engine, or nullptr. The recorder sets and clears it.
    [[nodiscard]] TakeRecorder* takeRecorder() const { return takeRecorder_; }
    // ADR-1521: live input through a capture backend -- the Core Audio one for multichannel sources, the synthetic
    // one in tests and benchmarks. Otherwise exactly useAudioInput().
    [[nodiscard]] Result<void> useAudioInputBackend(std::unique_ptr<audio::CaptureBackend> backend);

    // ---- live input sources (ADR-1521) -------------------------------------------------------------
    //
    // Channels (or linked pairs) of the open input, each analysed on its own and published as `stem.<key>.*` -- the
    // same names an offline stem publishes, so a scene routed on stems offline plays live with the buses patched to
    // inputs of those keys. A live source's key wins over an offline stem's while an input is open; offline stems
    // with no live counterpart read inactive then (there is no mix playing for them to follow).
    //
    // Keys are normalised as stems' are. A source on a channel the device lacks reads inactive, and so does every
    // source while the device is disconnected or its analysis has produced nothing for 250 ms. The map is the
    // machine's (the application keeps it in settings, by device), not the project's.
    void setInputSources(std::vector<audio::InputSource> sources);
    [[nodiscard]] const std::vector<audio::InputSource>& inputSources() const { return inputSources_; }
    // The channels the main mix (audio.*, the Sonic layer, the beat) averages; empty = every channel. A device with a
    // main-mix choice opens through the multichannel path, like one with sources.
    void setInputMainChannels(std::vector<std::uint32_t> channels);
    [[nodiscard]] const std::vector<std::uint32_t>& inputMainChannels() const { return inputMain_; }
    // Whether source `index` published live audio on the last frame.
    [[nodiscard]] bool inputSourceActive(std::size_t index) const {
        return index < inputActive_.size() && inputActive_[index] != 0;
    }
    [[nodiscard]] const analysis::ChannelAnalysis* channelAnalysis() const { return channels_.get(); }
    // ADR-1521: milliseconds from the newest sample of the analysed window to the render frame that put a live
    // source's onset on the bus -- capture, ring, analysis and the wait for a render frame -- over the recent events.
    struct InputLatency {
        std::size_t events = 0;
        double p50Ms = 0.0, p99Ms = 0.0, maxMs = 0.0;
    };
    [[nodiscard]] InputLatency inputLatency() const;

    // ---- live Sonic input (ADR-1025) ----
    // Live notes from the MIDI input (every source the control map's MIDI filter admits) and live timbre from
    // whatever the live analysis runner hears -- the audio input when one is open, else the playing file -- feed the
    // Sonic Character and Musical Context in place of the project's MIDI file and precomputed timbre. Live mode only
    // (an error otherwise). Off: nothing live runs and the file path is exactly as before. A project whose `sonic`
    // block says `"live": true` turns it on when the live editor opens it; any other project turns it off.
    [[nodiscard]] Result<void> setLiveSonic(bool enabled);
    [[nodiscard]] bool liveSonic() const { return liveSonic_.running(); }
    // ADR-3444: live input is what this is being run for, not just a project with no song sitting open with its live
    // signals on: a live project, --live, an open audio input or a show that reacts to it.
    [[nodiscard]] bool liveInputOn() const {
        return liveSonic_.running() && (projectIsLive() || liveForced_ || input_ != nullptr ||
                                        showReaction_ == ShowReaction::LiveInput);
    }
    // ADR-3320: live input is running because an edit of the project switched it on (the live-mode tool, or its undo or
    // redo), not because a person did. The app then opens no capture device, changes no MIDI input and starts no
    // transport; `setLiveSonic` (Show setup, a load, --live) clears it.
    [[nodiscard]] bool liveSonicFromEdit() const { return liveSonic_.running() && liveSonicFromEdit_; }
    // The open project is made to be played (`sonic.live`, ADR-1025). Its transport is endless (ADR-1342).
    [[nodiscard]] bool projectIsLive() const;
    // ---- live input without a switch (ADR-3444) ----
    // The project has a song: an audio clip, whether it plays or is set aside behind an open input.
    [[nodiscard]] bool hasSong() const { return !audioClips_.empty(); }
    // Without being asked, this project is for live input: it has no song, or it is made to be played.
    [[nodiscard]] bool performsLive() const { return projectIsLive() || !hasSong(); }
    // What a show on a project reacts to, while one is up. None outside a show.
    enum class ShowReaction : std::uint8_t { None, Song, LiveInput };
    void setShowReaction(ShowReaction reaction);
    [[nodiscard]] ShowReaction showReaction() const { return showReaction_; }
    // --live: the run asked for live input, whatever the project holds.
    void setLiveForced(bool forced) { liveForced_ = forced; }
    // Turns the live signals on or off to match the rule: on with no song, in a project made to be played, under an
    // open audio input and in a show that reacts to it. Signals only unless one of the first two. In the live editor
    // only (never a render, never while a take or a rehearsal feeds the engine). Every `update` calls it.
    void applyLiveRule();
    // Called by ControlHub for every MIDI message; true when the note model used it.
    bool liveSonicMidi(const control::MidiMessage& message);
    [[nodiscard]] sonic::LiveSonic::Status liveSonicStatus() const { return liveSonic_.status(liveFrameSeconds_); }
    // The live panel's smoothing: a multiplier on the character's time constants (1 = as the project specifies).
    void setLiveSonicSmoothing(float scale) { liveSonic_.setSmoothing(scale); }
    [[nodiscard]] float liveSonicSmoothing() const { return liveSonic_.runtime().timeScale(); }
    [[nodiscard]] const sonic::LiveTimbre* liveTimbre() const { return liveTimbre_.get(); }
    // Seconds on the live clock at the start of the current frame.
    [[nodiscard]] double liveSonicSeconds() const { return liveFrameSeconds_; }
    [[nodiscard]] std::uint64_t liveSonicFrameNs() const { return liveFrameNs_; }
    // ADR-3337: the take frame being drawn, or null.
    [[nodiscard]] const TakeRun* takeRun() const { return takeRun_; }
    // ADR-1605: the events the last update fired, kept past its end-of-frame clearEvents() for a per-frame log (the
    // --sonic-live-log). Indexed by SignalId: the event's strength, or 0 when it did not fire. Off unless asked for.
    void setKeepFrameEvents(bool keep) { keepFrameEvents_ = keep; }
    [[nodiscard]] const std::vector<float>& frameEvents() const { return frameEvents_; }
    // ADR-3359: live audio input, or a live project with no song loaded. The beat is then a MIDI clock that has a
    // tempo and otherwise the transport's tempo (`kDefaultLiveBpm` when none was set), whatever `tempoSource` says.
    static constexpr double kDefaultLiveBpm = 120.0;
    [[nodiscard]] bool liveTempo() const {
        return input_ != nullptr ||
               (!(audioDurationSeconds() > 0.0) &&
                (projectIsLive() || (liveSonic_.running() && (liveForced_ || showReaction_ == ShowReaction::LiveInput ||
                                                              (!hasSong() && controlHub_.midiClock().present())))));
    }
    // Tempo source (saved in the project's "control" block as "tempoSource").
    void setTempoSource(TempoSource source);
    [[nodiscard]] TempoSource tempoSource() const { return tempoSource_; }
    // True when this frame's beat clock came from the MIDI clock (source selected and running).
    [[nodiscard]] bool midiClockActive() const { return midiClockActive_; }

    // ---- tempo and where it came from (ADR-394) ----
    //
    // One resolution, used by the transport readout AND by the beat clock, so the number an artist
    // reads can never disagree with the number driving the picture. Precedence, highest first:
    //
    //   UserOverride     the artist typed it -- never silently replaced by anything below
    //   ExternalClock    a running MIDI clock, because selecting it is itself a user act
    //   EmbeddedMetadata the BPM written into the imported file
    //   Detected         the analyzer's estimate
    //   None             nothing knows
    //
    // Note what this does NOT do: an embedded BPM outranks the analyzer for the tempo *number*
    // only. Beat phase, the beat count and the whole beat grid still come from analysis, because a
    // BPM tag does not contain them. Metadata supplies the scalar; analysis supplies the grid.
    [[nodiscard]] audio::AudioTempo tempo() const;
    // The resolved tempo's bpm and provenance without the diagnostic strings. Identical precedence
    // -- it IS the precedence, which `tempo()` then decorates -- and it allocates nothing, which
    // matters because the beat clock asks every frame and a metadata format string is past SSO.
    [[nodiscard]] std::pair<audio::TempoProvenance, double> resolvedTempo() const;
    // The tempo embedded in the loaded arrangement's audio, whether or not it is the one in force.
    // Kept separately so the UI can say "the file says 128, you have set 130".
    [[nodiscard]] const audio::AudioTempo& embeddedTempo() const { return embeddedTempo_; }
    // The artist's number. Setting it makes it win over everything below; clearing returns the
    // project to whatever the file and the analyzer say.
    void setTempoOverride(double bpm);
    // ADR-3359: the player's beat while live. Both do nothing when the tempo is not live.
    // Says that now is beat 1 of a bar.
    void beatOneNow() { markBeat(0); }
    // One tap of a tapped tempo: the first of a run is beat 1, and from the second the taps give the transport's
    // tempo. A MIDI clock owns the tempo while it has one, so a tap then does nothing.
    void tapTempo();
    void tapTempoAt(double seconds); // `seconds` on any steady clock
    // Marks the beat as `beatOneNow` (0) or a later tap of a run (the number of beats after its first) does.
    void markBeat(int beatsAfterBarStart);
    // A MIDI clock is giving the live tempo.
    [[nodiscard]] bool clockDrivesLiveTempo() const { return liveTempo() && midiClockActive_; }
    void clearTempoOverride();
    [[nodiscard]] const audio::AudioTempo& tempoOverride() const { return tempoOverride_; }
    // ADR-1783: the manual beat clock. One hand-marked beat (seconds on the project clock; it is beat 1 of a bar)
    // with the tempo override IS the file's beat clock: beats at anchor + k x 60 / bpm, `beat.source` 4, over any
    // analysed grid. Marking with no override first sets the override to the tempo in force. A MIDI clock still wins
    // while it runs; live input keeps its tracker. Clearing the override clears the mark.
    void setBeatAnchor(double seconds);
    void clearBeatAnchor();
    [[nodiscard]] std::optional<double> beatAnchor() const { return beatAnchor_; }
    [[nodiscard]] bool manualBeatClock() const { return tempoOverride_.available && beatAnchor_.has_value(); }

    // ---- outputs (milestone 1.2): the application owns the windows; the engine only carries the
    // project's "outputs" block so it saves and loads with everything else ----
    [[nodiscard]] const nlohmann::json& outputsJson() const { return outputs_; }
    void setOutputsJson(nlohmann::json outputs) { outputs_ = std::move(outputs); }

    // ---- offline render settings (milestone 1.0), saved in the project under "render" ----
    [[nodiscard]] RenderSettings& renderSettings() { return render_; }
    [[nodiscard]] const RenderSettings& renderSettings() const { return render_; }
    // ADR-2203: the project's `editor.draft` block (empty: the declarations' defaults, the clock frozen).
    [[nodiscard]] const rendering::EditorDraft& editorDraft() const { return editorDraft_; }
    void setEditorDraft(rendering::EditorDraft draft) { editorDraft_ = std::move(draft); }
    // ADR-2900: how the timeline's tracks are grouped (the project's `timelineGroups` block). Presentation only: nothing
    // that plays the piece reads it. Written through `document.patch {project}` (one undo entry, no re-bake), so it is
    // read-only here. The revision moves whenever the block is installed (a load, a patch, an undo).
    [[nodiscard]] const seq::TimelineGroups& timelineGroups() const { return timelineGroups_; }
    [[nodiscard]] std::uint64_t timelineGroupsRevision() const { return timelineGroupsRevision_; }
    // ADR-2900: which timeline groups are collapsed (`editor.timeline.collapsed`). View state: saved with the project,
    // never an undo entry.
    [[nodiscard]] const std::vector<std::string>& timelineCollapsed() const { return timelineCollapsed_; }
    void setTimelineCollapsed(std::vector<std::string> ids) {
        if (ids != timelineCollapsed_) {
            timelineCollapsed_ = std::move(ids);
            ++timelineCollapsedRevision_;
        }
    }
    // Moves whenever the folded set changes, by whoever changes it (the panel, a `timeline.fold` call, a load).
    [[nodiscard]] std::uint64_t timelineCollapsedRevision() const { return timelineCollapsedRevision_; }
    // ADR-3010/3012: how the timeline is laid out for this project (`editor.timeline`): its track height ("compact",
    // "normal", "expanded"; empty = the Studio setting), per-track heights by actor id, and the flat view. View state,
    // saved with the project and never an undo entry. The engine keeps the names; the panel reads them.
    struct TimelineView {
        std::string density;
        std::map<std::string, std::string> trackDensity;
        bool flat = false;
        // ADR-3050: the fixed "Parameters" and "Routes" sections that are open (`seq::kSectionParams`, `kSectionRoutes`);
        // a section is folded unless named here.
        std::vector<std::string> open;
        friend bool operator==(const TimelineView&, const TimelineView&) = default;
    };
    [[nodiscard]] const TimelineView& timelineView() const { return timelineView_; }
    void setTimelineView(TimelineView view) {
        if (!(view == timelineView_)) {
            timelineView_ = std::move(view);
            ++timelineViewRevision_;
        }
    }
    [[nodiscard]] std::uint64_t timelineViewRevision() const { return timelineViewRevision_; }
    // ADR-2973: the organising pass. The first organising call of an agent request records the block as it was before
    // it; at the end of the request the edit-history sink splits the pass into its own undo entry ("Organised the
    // timeline"). `take` hands the mark over and clears it; `clear` drops it (a request beginning).
    void markTimelineOrganise() {
        if (!timelineOrganiseMark_) {
            timelineOrganiseMark_ = timelineGroups_;
        }
    }
    [[nodiscard]] std::optional<seq::TimelineGroups> takeTimelineOrganiseMark() {
        return std::exchange(timelineOrganiseMark_, std::nullopt);
    }
    void clearTimelineOrganiseMark() { timelineOrganiseMark_.reset(); }
    // The path tracer's authored settings (ADR-366). A peer of the render settings, not a member
    // of them: the two renderers share a resolution and nothing else.
    [[nodiscard]] PathTraceSettings& pathTraceSettings() { return pathTrace_; }
    [[nodiscard]] const PathTraceSettings& pathTraceSettings() const { return pathTrace_; }

    // ---- timeline (milestone 0.8) ----
    // ---- effects (ADR-702) -----------------------------------------------------------------------
    //
    // The scene's ONE effect list, every owner's: the *live* set, which is the composition's authored
    // instances with this frame's modulation applied. `Composition::effects()` is what a save
    // writes. There is no second list: ADR-207's `worldEffects` and ADR-230's `atmosphericEffects`
    // were merged into this one by ADR-702, with one parameter group (`fx/<id>/...`), one
    // serialiser and one evaluator.
    [[nodiscard]] const std::vector<world::EffectInstance>& effects() const { return effects_; }
    [[nodiscard]] const world::EffectParameters& effectParameters() const { return effectParams_; }
    // Replaces the whole list: validates it, writes it to the composition so a save carries it, and
    // re-registers the `fx/...` parameters (unbinding and rebinding the timeline and the routes
    // around the change, because both hold pointers into the parameters that are about to go).
    // Refuses the whole set the way `Composition::setEffects` does and leaves everything as it was.
    //
    // The values registered are the ones in `effects` -- so a caller that means to keep what the
    // sliders say now must capture them first. `editEffects` does that; prefer it.
    [[nodiscard]] Result<void> setEffects(std::vector<world::EffectInstance> effects);
    // The one mutation path for the editor (ADR-702): hands `edit` the authored list with every
    // parameter's current BASE value captured into it, then installs the result with `setEffects`.
    // Add, remove, duplicate, reorder, enable, change a structural field -- all of them are an
    // `edit` over a list, which is what lets undo record one before/after pair for each.
    [[nodiscard]] Result<void> editEffects(const std::function<Result<void>(std::vector<world::EffectInstance>&)>& edit);
    // The authored list with the current base values captured -- what `editEffects` hands its edit,
    // and what an undo snapshot records.
    [[nodiscard]] std::vector<world::EffectInstance> capturedEffects() const;
    // What happened to each instance on the last evaluated frame (indexed like `effects()`): drawn,
    // dormant, disabled, dropped because its stage's GPU capacity was full, or orphaned because its
    // owner is not in the scene. The Effects panel reads it; before ADR-702 the evaluator counted
    // drops and nothing read the count.
    [[nodiscard]] std::span<const world::EffectStatus> effectStatus() const { return effectStatus_; }
    [[nodiscard]] world::EffectStatus effectStatus(std::string_view id) const;
    // ADR-703. The sentence that goes with a Dropped / Partial / Orphaned status: which budget or
    // which part, from the builder that decided. Empty for the other statuses. Builders that know
    // more write it through `effectStatusReasons()`; the evaluator fills the generic ones.
    [[nodiscard]] std::string_view effectStatusReason(std::string_view id) const;
    // §68. The fields this scene publishes, as of the last `update()`. Read by the Effects panel so
    // the subscription combo offers names that exist rather than a free-text box.
    [[nodiscard]] const world::fields::FieldBus& fieldBus() const { return fieldBus_; }

    // ADR-392. Attaches an effect's default audio routes and returns how many were added.
    //
    // Called when somebody **adds** an effect, which is a gesture, not a load. It deliberately is
    // not inside `setEffects`: that call also runs when a project is opened, and a project whose
    // author deleted every route must not grow them back each time it is loaded. A no-op when
    // something already automates this effect, so pressing the button twice does not stack routes.
    // A route whose target does not resolve is skipped rather than written.
    std::size_t addDefaultEffectRoutes(std::string_view effectId);

    // ADR-703. An entity was renamed: every effect it owned moves to the new name (`renameEffectOwner`
    // in effect_stack.hpp), and so does every route reading its `entity.<name>.*` signals -- which
    // includes each default route resolved from an `owner.` source. Returns how many effects moved.
    Result<std::size_t> renameEffectOwner(const world::EffectOwner& from, const world::EffectOwner& to);

    // ADR-703: HIST, the transform history of every entity some effect or route subscribes to,
    // recorded once per simulation step and carried in the ADR-700 checkpoint (see
    // world/effects/history_bank.hpp). What `entity.<name>.*` signals, `EffectSceneQuery::nodeVelocity`
    // and the Trail read.
    [[nodiscard]] const world::HistoryBank& historyBank() const { return historyBank_; }

    // The director's cut, flattened to what an effect needs for time gating (ADR-207): the film's
    // **focus schedule**. Installed by `app::installSequence` and replaced or removed only by an
    // explicit re-bake or `app::discardDirectorsCut` (ADR-582). Taking the camera back does NOT
    // clear it: who is steering the camera and when the film holds each hero are different facts,
    // and `CameraTravel` and `HeroFocus` effects follow the schedule whether the director is
    // steering or parked. Empty means no cut was ever made, and those effects never activate.
    void setShotSpans(std::vector<world::ShotSpan> spans) { shotSpans_ = std::move(spans); }
    [[nodiscard]] std::span<const world::ShotSpan> shotSpans() const { return shotSpans_; }
    // ADR-947: the cut that `HeroFocus` and `CameraTravel` effects actually gate on. The director's
    // focus schedule above when there is one -- Song mode and every baked cut, unchanged -- and
    // otherwise the composition's authored camera track read as one (`scene::authoredShotSpans`):
    // each shot holds its subject (its "Focuses on", else its camera's aim node, else its follow
    // node) and each cut to a new camera travels to it. Empty under a continuous take, which owns the
    // frame, and with neither. Derived from the camera track and cached until the track changes, so
    // a seek sees exactly the spans a play does.
    [[nodiscard]] std::span<const world::ShotSpan> effectShots() const;
    // Which of the two `effectShots` is: true when it is the authored camera track's.
    [[nodiscard]] bool effectShotsFromAuthoredCut() const;

    // ADR-582: the half of a director's cut that *steers the camera*, taken off the camera and kept.
    //
    // `app::releaseDirectedCamera` moves the director-owned camera tracks, the aim-follow table and
    // the directed camera shots here instead of erasing them, and `app::resumeDirectedCamera` moves
    // them back unchanged. Held on the engine rather than in the application's `DirectorState` for
    // the reason `autoDirector_` is: it is saved with the project (`parkedDirector`), because a
    // parked cut that only lived in memory is a cut the next session does not have.
    //
    // The tracks are kept out of the timeline rather than disabled inside it. A disabled track still
    // answers `findTrack`, so the first camera key somebody recorded while parked would have landed
    // on the director's own track and changed the cut that "Resume" promises to restore exactly.
    [[nodiscard]] const ParkedDirectorsCut& parkedCut() const { return parkedCut_; }
    void setParkedCut(ParkedDirectorsCut cut) { parkedCut_ = std::move(cut); }
    [[nodiscard]] bool directorParked() const { return !parkedCut_.empty(); }

    // Bumped every time the scene controller is replaced -- a project load, a scene swap, an
    // assistant rollback. The director's state compares it so a revision counter from one scene is
    // never read as a change in the next one (ADR-582: that coincidence was an implicit re-cut).
    [[nodiscard]] std::uint64_t sceneGeneration() const { return sceneGeneration_; }
    // ADR-1390: bumped when a project or a scene document *replaces* the open one (loadProject, loadComposition,
    // newProject) -- not on an assistant rollback or a re-flatten, which `sceneGeneration` also counts. Whatever the
    // editor holds about the open project outside this engine (its overlays, its selection, its renderer history) is
    // reset when this moves, in one place (`Application::resetProjectViewState`), however the load was asked for.
    [[nodiscard]] std::uint64_t projectGeneration() const { return projectGeneration_; }
    // ADR-1700: the name scene-scope MIDI mappings are kept under: the file name of the project's scene (a composition or
    // a glTF), "inline" for a composition saved inside the project, "orb" for the built-in scene. A file name rather than
    // a path, so it is the same on another computer.
    [[nodiscard]] std::string midiSceneKey() const;
    // ADR-1392: the decoded-asset cache, for the checks that its size follows the open project.
    [[nodiscard]] const assets::AssetRegistry& assetRegistry() const { return registry_; }

    // ADR-225: the Auto-director's controls, saved with the project.
    //
    // Here rather than in `DirectorState` -- which is a member of the running `Application` and of
    // nothing that is written anywhere -- because the project file is what `saveProject` writes and
    // what an offline render loads. `Application` mirrors the panel's live copy into this one, and
    // takes it back after a load; nothing in the engine reads it, exactly as nothing in the engine
    // reads `shotSpans_` except to hand it on.
    [[nodiscard]] AutoDirectorSettings& autoDirector() { return autoDirector_; }
    [[nodiscard]] const AutoDirectorSettings& autoDirector() const { return autoDirector_; }

    // ADR-249: the authored song plan -- what each section of the piece asks the camera to do.
    //
    // Here for the same reasons the settings above are: the project file is what `saveProject`
    // writes and what an offline render loads, and a Song Mode render that does not carry the plan
    // is a Song Mode render of nothing. Nothing in the engine reads it; the Auto-director does.
    //
    // **This is the plan the director is directed to, not a copy of anybody's song structure.** An
    // empty plan is the normal state: Song Mode then derives one from the analyzed structure
    // (`songPlanForEngine`), which is what makes the beginner path work before anybody has authored
    // a single intent.
    [[nodiscard]] SongPlan& songPlan() { return songPlan_; }
    [[nodiscard]] const SongPlan& songPlan() const { return songPlan_; }

    // ---- Director Plans (ADR-755) -------------------------------------------------------------
    //
    // The plans whose content this project contains, kept as that content's PROVENANCE (the
    // owner's ruling of 2026-09-24): a follow-up request revises the plan that made a shot rather
    // than starting again. Saved under "directingPlans", only when there is one. A plan this build
    // cannot read (a newer schema) is kept verbatim and written back, never dropped by a save.
    [[nodiscard]] std::vector<directing::Plan>& directingPlans() { return directingPlans_; }
    [[nodiscard]] const std::vector<directing::Plan>& directingPlans() const { return directingPlans_; }
    [[nodiscard]] const std::vector<nlohmann::json>& unreadableDirectingPlans() const {
        return unreadableDirectingPlans_;
    }
    // ADR-931: what the evaluator said about plan revisions and candidates, oldest first. Records,
    // not content: saved under "directingEvaluations" beside the plans (only when there is one), and
    // outside the edit history -- an undo does not un-evaluate anything.
    [[nodiscard]] std::vector<directing::EvaluationReport>& directingEvaluations() { return directingEvaluations_; }
    [[nodiscard]] const std::vector<directing::EvaluationReport>& directingEvaluations() const {
        return directingEvaluations_;
    }

    // ---- staging (ADR-929) ---------------------------------------------------------------------
    //
    // The scene's staging -- the actors and scenarios of ADR-209 -- as the session holds it, each
    // scenario parameter's value taken from its parameter's base: what a set piece's slider set,
    // rather than what the description was installed with. What the Director fingerprints.
    [[nodiscard]] stage::StagingDesc capturedStaging() const;
    // Installs a staging description: validated whole first (a refusal leaves everything as it was),
    // then the scenarios' parameters re-registered, the timeline and routes re-bound to them, the
    // staging bus events declared, and the current second re-simulated -- a director handed new
    // scenarios mid-film is only where a play from zero would have it after a replay (ADR-671). The
    // project saves it under "staging" when it is not the scene file's.
    [[nodiscard]] Result<void> setStaging(stage::StagingDesc staging);

    [[nodiscard]] params::Timeline& timeline() { return timeline_; }
    [[nodiscard]] const params::Timeline& timeline() const { return timeline_; }
    // The clock the timeline is evaluated against this frame: audio time (render time without
    // audio) and beats from the beat clock.
    [[nodiscard]] const params::TimelineClock& timelineClock() const { return timelineClock_; }
    // Records a key for `path` at the current timeline time with the parameter's base value.
    params::Track* recordKey(const std::string& path, int component = -1,
                             params::KeyInterp interp = params::KeyInterp::Linear,
                             params::TimeBase base = params::TimeBase::Seconds);
    // Index of the cue currently in effect (-1 = none) and its morph progress.
    [[nodiscard]] params::Timeline::CueState cueState() const { return cueState_; }

    // Built-in signals published every frame: time.seconds, time.progress, time.playing,
    // beat.phase, beat.pulse (event), beat.count, beat.bpm, beat.bar and the phrase and section
    // counters -- every one of them read through `meter()` (ADR-896) -- and section.* from the
    // sequence's section timeline (ADR-899).
    struct TimeSignals {
        signals::SignalId seconds = signals::kInvalidSignal;
        signals::SignalId progress = signals::kInvalidSignal;
        signals::SignalId playing = signals::kInvalidSignal;
        signals::SignalId beatPhase = signals::kInvalidSignal;
        signals::SignalId beatPulse = signals::kInvalidSignal;
        signals::SignalId beatCount = signals::kInvalidSignal; // the musical beat: 0 = bar 1 beat 1
        signals::SignalId bpm = signals::kInvalidSignal;
        signals::SignalId barPhase = signals::kInvalidSignal;
        // Musical structure above the bar (ADR-041): a phrase is `phraseBars` bars, a section is
        // `sectionPhrases` phrases. States and slow escalations key to these rather than to beats.
        signals::SignalId phrasePhase = signals::kInvalidSignal;  // 0..1 through the current phrase
        signals::SignalId phraseCount = signals::kInvalidSignal;  // phrases since bar 1
        signals::SignalId phrasePulse = signals::kInvalidSignal;  // event at each phrase boundary
        signals::SignalId sectionPhase = signals::kInvalidSignal; // 0..1 through the current section
        signals::SignalId sectionCount = signals::kInvalidSignal;
        // ADR-899: the authored section timeline (`sequence().sectionTimeline`), which the counters
        // above know nothing about.
        signals::SignalId timelineSection = signals::kInvalidSignal;  // section.index (-1 = none)
        signals::SignalId timelineProgress = signals::kInvalidSignal; // section.progress, 0..1
        signals::SignalId timelineEnergy = signals::kInvalidSignal;   // section.energy, the section's own
        signals::SignalId timelineChange = signals::kInvalidSignal;   // section.change (event)
        // ADR-1724: which clock `beat.*` is reading -- 0 none, 1 MIDI clock, 2 the analysed grid (a whole-file
        // estimate: one tempo and one confidence, so it has no lock state to show), 3 the live tracker
        signals::SignalId clockSource = signals::kInvalidSignal;      // beat.source
    };
    [[nodiscard]] const TimeSignals& timeSignals() const { return timeSignals_; }

    // ---- musical time (ADR-896) -----------------------------------------------------------------
    //
    // The one definition every beat-to-bar conversion reads: the bus, music.*, the LFOs, the
    // timeline's beats time base, the shaders' bar input, the effect triggers, the sequencer's bars
    // and the Director's "bar N beat M". Resolved per call from what the project pins over what the
    // analysis estimated:
    //   downbeat      `barOffsetBeats()` when pinned, else the track's estimate (0 without one, and
    //                 always 0 for a MIDI clock, whose beat 0 is its own downbeat)
    //   phraseBars    `phraseBarsPinned()` when pinned, else the estimate, else 4
    //   sectionPhrases the project's (default 4)
    //
    // The three settings are exposed parameters -- Parameters panel > music > meter, and the World
    // Inspector -- saved in the project's `parameters` like any other:
    //   music/meter/bar1Beat        "bar 1 starts on beat": the beat of the beat clock (0 = the first
    //                               tracked beat) on which bar 1 begins; -1 = detect (the estimate)
    //   music/meter/phraseBars      "bars per phrase"; 0 = detect
    //   music/meter/sectionPhrases  "phrases per section"
    struct MeterSettings {
        int bar1Beat = -1;
        int phraseBars = 0;
        int sectionPhrases = 4;
    };
    static constexpr const char* kBar1BeatPath = "music/meter/bar1Beat";
    static constexpr const char* kPhraseBarsPath = "music/meter/phraseBars";
    static constexpr const char* kSectionPhrasesPath = "music/meter/sectionPhrases";
    [[nodiscard]] analysis::Meter meter() const;
    // Where `meter()`'s downbeat and phrase length came from: the analysis's estimate, or a pinned
    // value or the default. What `audio.get_analysis` reports beside a setting left on "detect", so an artist can see
    // what the analysis decided before pinning.
    struct MeterSource {
        bool downbeatDetected = false;
        bool phraseDetected = false;
        float downbeatConfidence = 0.0f; // the estimate's, 0..1; 0 when the downbeat was not detected
    };
    [[nodiscard]] MeterSource meterSource() const;
    [[nodiscard]] MeterSettings meterSettings() const;
    void setMeterSettings(const MeterSettings& settings);
    // The pinned bar phase, or nothing when it is detected.
    [[nodiscard]] std::optional<int> barOffsetBeats() const {
        const int b = meterSettings().bar1Beat;
        return b >= 0 ? std::optional<int>(b) : std::nullopt;
    }
    void setBarOffsetBeats(std::optional<int> beats) {
        MeterSettings m = meterSettings();
        m.bar1Beat = beats ? std::max(0, *beats) : -1;
        setMeterSettings(m);
    }
    // Musical structure: bars per phrase and phrases per section. Setting the phrase length pins it;
    // clearing it hands it back to the estimate.
    [[nodiscard]] int phraseBars() const { return meter().phraseBars; }
    void setPhraseBars(int bars) {
        MeterSettings m = meterSettings();
        m.phraseBars = std::max(1, bars);
        setMeterSettings(m);
    }
    void clearPhraseBars() {
        MeterSettings m = meterSettings();
        m.phraseBars = 0;
        setMeterSettings(m);
    }
    [[nodiscard]] std::optional<int> phraseBarsPinned() const {
        const int b = meterSettings().phraseBars;
        return b > 0 ? std::optional<int>(b) : std::nullopt;
    }
    [[nodiscard]] int sectionPhrases() const { return std::max(1, meterSettings().sectionPhrases); }
    void setSectionPhrases(int phrases) {
        MeterSettings m = meterSettings();
        m.sectionPhrases = std::max(1, phrases);
        setMeterSettings(m);
    }
    // The beat clock's musical position this frame (0 = bar 1 beat 1) and how far through the bar.
    [[nodiscard]] double musicalBeats() const { return sourceContext_.musicalBeats; }
    [[nodiscard]] float barPhase() const { return bus_.value(timeSignals_.barPhase); }
    [[nodiscard]] const signals::SourceContext& sourceContext() const { return sourceContext_; }
    [[nodiscard]] bool hasAudio() const { return audioFile_ != nullptr; }
    // While a live input is open the project's song is set aside: not played, not analysed against, and `hasAudio()` is
    // false. The project still holds it (`audioClips()`, and what it saves), and closing the input puts it back.
    [[nodiscard]] bool songSetAside() const { return heldSong_.has_value(); }
    // The file name(s) of the song that is set aside; empty when none is.
    [[nodiscard]] std::string setAsideSongName() const {
        std::string names;
        for (const audio::AudioClip& clip : audioClips_) {
            if (heldSong_) {
                names += (names.empty() ? "" : ", ") + clip.file.filename().string();
            }
        }
        return names;
    }
    // Tests: the player a Live engine uses, such as a `Pulled` one, which opens no output device. Before any audio.
    void setAudioPlayer(std::unique_ptr<audio::AudioPlayer> player) { player_ = std::move(player); }

    // ---- the audio arrangement (ADR-103) ---------------------------------------------------------
    //
    // A piece can be made of several files: a stem set, a song with a spoken outro, two cues with a
    // gap. The clips are mixed down to one buffer and that buffer is installed exactly as a loaded
    // file is, so the player, the analyzer, the waveform and the transport are unchanged -- a
    // one-clip arrangement is bit-identical to the file it names, which is what makes routing
    // `loadAudio` through here safe.
    [[nodiscard]] const std::vector<audio::AudioClip>& audioClips() const { return audioClips_; }
    [[nodiscard]] Result<void> setAudioClips(std::vector<audio::AudioClip> clips);
    // Re-mixes the current clips and installs the result. Called after an edit to one of them.
    [[nodiscard]] Result<void> rebuildAudio();
    // What the last mix did, for the sequencer's lane labels and the warnings list.
    [[nodiscard]] const audio::MixReport& audioMix() const { return audioMix_; }
    // Changes whenever the installed audio changes -- a load, a re-mix after a clip edit, or the
    // audio going away. Anything that caches something derived from it (a waveform summary, a beat
    // grid) keys on this.
    //
    // Not on the `AudioFile*`, which is what the sequencer used to do. The file is freed and a new
    // one allocated on every re-mix, and an allocator may hand back the same address -- so a cache
    // comparing pointers concluded "same file" about a different mix and kept drawing the old
    // waveform under the new clips. That was rare when audio changed only on an explicit load and
    // became likely the moment a clip drag started re-mixing.
    [[nodiscard]] std::uint64_t audioRevision() const { return audioRevision_; }
    // Whether the audio of `revision` is the audio loaded now: nothing changed it, or a take played, and the same
    // audio was put back after it (loaded again, or given back after being set aside for the take's input).
    [[nodiscard]] bool sameAudioAs(std::uint64_t revision) const {
        return revision == audioRevision_ || (revision == audioLeftAt_ && audioRevision_ == audioBackAt_);
    }
    // A take is playing: what is in the engine is the take's. Work that was started before it keeps its result
    // until the take is over.
    struct AudioPlace {
        std::uint64_t revision = 0;
        std::filesystem::path path;
        Hash128 track;
    };
    [[nodiscard]] AudioPlace audioPlace() const { return {audioRevision_, audioPath_, trackKey_}; }
    void audioCameBack(const AudioPlace& was) {
        if (was.path != audioPath_ || was.track != trackKey_) {
            return; // other audio
        }
        if (was.revision != audioBackAt_) {
            audioLeftAt_ = was.revision; // else: left again before anything changed the audio
        }
        audioBackAt_ = audioRevision_;
    }
    [[nodiscard]] bool takeReplaying() const { return takeReplaying_; }
    void setTakeReplaying(bool replaying) { takeReplaying_ = replaying; }
    // ---- analysis stems (ADR-1520) --------------------------------------------------------------
    //
    // Files analysed beside the mix and published as `stem.<key>.*`; never played, never mixed (the arrangement above
    // is the only thing the device hears). Saved as `assets.stems`.
    struct StemState {
        audio::StemSource source;
        audio::StemReport report;                         // the file check
        std::vector<audio::StemDiagnostic> mix;           // against the current mix; recomputed when it changes
        std::shared_ptr<const analysis::StemTrack> track; // null when the file could not be analysed
        std::shared_ptr<const std::vector<float>> probe;  // ADR-1632: the stem-set check's probe (null with no track)
        bool fromCache = false;                           // ADR-3071: the analysis was read, not run
    };
    [[nodiscard]] const std::vector<StemState>& stems() const { return stems_; }
    // Replaces the stem list. Keys are kept as given when valid and unique; an empty, invalid or repeated key is made
    // from the label (`audio::makeStemKey`) and the change is noted as a project warning. Only stems whose file or tier
    // changed are decoded and analysed again (in parallel, one thread per stem); a new label or offset is free. Every
    // problem is a diagnostic on its stem and a project warning naming the file; nothing here fails the call.
    void setStems(std::vector<audio::StemSource> stems);
    // Changes whenever the stem list, a stem's analysis or its offset changes.
    [[nodiscard]] std::uint64_t stemsRevision() const { return stemsRevision_; }
    // ADR-1632: the stem-set check against the current mix (its per-stem findings are also in each StemState::mix).
    [[nodiscard]] const audio::StemSetCheck& stemSetCheck() const { return stemSet_; }

    // ---- the project document, block by block (ADR-2397, E1) ------------------------------------------------------
    //
    // The blocks `document.patch {document: "project"}` can write, each by the reader `loadProject` uses and the writer
    // `projectDocument` uses (one function each, so a patch, a load, a save, a transaction's rollback and an undo cannot
    // disagree about what a block is). A block's value is the JSON the project holds under its key; null is the block
    // absent, which is the default and what a load of a document without it gives.
    //
    // Keys: live, feeds, assets.stems, assets.audio (`assets.audio` or `assets.audioClips`, an object holding either),
    // transport, render, pathtrace, sequence, cameraShotSpans, parkedDirector, autoDirector, effects, sources.
    [[nodiscard]] static std::span<const std::string_view> patchableProjectBlocks();
    // ADR-3186: the blocks the snapshot and the edit history also restore, which document.patch does not write
    // ("shaders"). `projectBlock`, `checkProjectBlock` and `applyProjectBlocks` take them like the patchable ones.
    [[nodiscard]] static std::span<const std::string_view> snapshotOnlyProjectBlocks();
    // ADR-3203: the project's creative direction (five short texts; "creativeDirection" is a snapshot-only block, so
    // document.patch cannot write it and only `project.set_creative_direction` does).
    [[nodiscard]] const params::CreativeDirection& creativeDirection() const { return creativeDirection_; }
    // ADR-3421: the parameters the project puts on the Perform page.
    [[nodiscard]] const std::vector<params::PerformControl>& performControls() const { return performControls_; }
    // ADR-3371: what the person has approved ("approved" in the project file). No snapshot, undo or patch carries it; the
    // approval tools own it. `setApproved` marks the project edited when the list changed.
    [[nodiscard]] const params::ApprovedList& approved() const { return approved_; }
    void setApproved(params::ApprovedList next);
    // Moves on each change of the list, so that a rollback can tell the project is still unsaved.
    [[nodiscard]] std::uint64_t approvedChanges() const { return approvedChanges_; }
    // ADR-3204: the answers the project stored about its song ("songAnalysis" is a snapshot-only block too: document.patch
    // cannot write it and `audio.use_analysis` does). Nothing here analyses or asks a provider.
    [[nodiscard]] const std::optional<music::SongAnswers>& songAnalysis() const { return songAnalysis_; }
    // The same, only when it is about the song that is loaded (its hash is this song's); null for another song or none.
    [[nodiscard]] const music::SongAnswers* songAnalysisForLoadedSong() const;
    // The hash of the loaded song's samples, rate and channels; zero with no audio. Worked out once per installed song,
    // and only when something asks (a project with the block, or a tool).
    [[nodiscard]] Hash128 songHash() const;
    // Stores (or removes, when empty) the answers and re-reads the beat clock from them: one place, so undo, a load and the
    // tool all do the same thing.
    void setSongAnalysis(std::optional<music::SongAnswers> answers);
    // The providers `audio.analyze_song` asks. None until a host installs them (the app does at start-up; tests pass fakes),
    // so nothing in the engine can start one by itself.
    void setSongProviders(music::SongProviders providers) { songProviders_ = std::move(providers); }
    [[nodiscard]] const music::SongProviders& songProviders() const { return songProviders_; }
    // The directory a block's file references are relative to: the project's own, as `projectDocument` writes them.
    [[nodiscard]] std::filesystem::path projectBlockDir() const;
    // The block as a save writes it now.
    [[nodiscard]] nlohmann::json projectBlock(std::string_view key) const;
    // Document-only: reads `value` with the load's readers and says what is wrong with it. The load forgives a warning;
    // this does not. Changes nothing.
    // `AsRecorded` (ADR-3242): an undo puts back what the document said, a file that is not there included.
    enum class BlockFiles { Found, AsRecorded };
    [[nodiscard]] Result<void> checkProjectBlock(std::string_view key, const nlohmann::json& value,
                                                 BlockFiles files = BlockFiles::Found) const;
    // Checks every block, then installs them, in the order the load installs them. All or nothing: a block that fails to
    // install puts the blocks already installed back, and the result says so. The blocks already differ from the
    // project's (the caller compares); an unchanged block is a reinstall.
    [[nodiscard]] Result<void> applyProjectBlocks(const std::map<std::string, nlohmann::json>& blocks,
                                                  BlockFiles files = BlockFiles::Found);

    // ---- feeds (ADR-1580, ADR-1581) ---------------------------------------------------------------
    //
    // Which analysis source drives the beat clock and feeds each part of `response.*` (audio/feeds.hpp; saved as the
    // project's `feeds` block). A key names an offline stem, or while a live input is open the input source of that
    // key. A source a response feed names gets the hits tier. Nothing changes for a project with no feeds.
    [[nodiscard]] const audio::Feeds& feeds() const { return feeds_; }
    void setFeeds(audio::Feeds feeds);
    // The grid the beat clock, the metre, music.* and the timeline's beats run on: the mix's, or the beat feed's
    // stem's (offline). Empty with no audio.
    [[nodiscard]] const analysis::TrackedGrid& beatGrid() const { return grid_; }
    // What became of each feed, for the panels.
    struct FeedState {
        std::string key;        // the stem or input-source key
        bool resolved = false;  // a stem or (live) an input source of that key exists
        bool live = false;      // resolved to a live input source
        bool active = false;    // it has data now (live: the source is active; offline: the stem was analysed)
    };
    [[nodiscard]] FeedState feedState(const std::string& key) const;
    // ADR-1630: the stem a feed key names (a key, or "role.<role>": the first stem of that role); null for none.
    [[nodiscard]] const StemState* feedStem(const std::string& key) const;
    // The input source a feed key names (by key, or the first of its role), -1 for none.
    [[nodiscard]] int liveSourceIndex(const std::string& key) const;
    [[nodiscard]] std::uint64_t feedsRevision() const { return feedsRevision_; }

    // The decoded source behind a clip, for drawing its waveform. Null while it is missing.
    [[nodiscard]] std::shared_ptr<const audio::AudioFile> clipSource(const std::filesystem::path& p) const {
        return clipSources_.find(p);
    }
    [[nodiscard]] const std::filesystem::path& audioPath() const { return audioPath_; }
    [[nodiscard]] std::shared_ptr<const audio::AudioFile> audioFile() const { return audioFile_; }

    // ---- transport (ADR-102) --------------------------------------------------------------------
    //
    // These are the same five calls they have always been, and every caller -- the panels, the
    // keyboard, the OSC/MIDI control map, the AI tools, the UI script driver -- keeps working. What
    // changed is what is behind them: the application's `Transport`, rather than the audio device.
    //
    // Before this, "playing" meant "the audio device is running", so a project with no audio could
    // not be played, paused, seeked or stopped at all, and one with audio stopped at the end of the
    // wav however long the sequence was.
    //
    // `play()` still returns a Result because it can still fail -- an audio device that will not
    // start, say -- but no longer fails merely for want of a file.
    [[nodiscard]] Result<void> play();
    void pause();
    void togglePlay();
    void stop();
    void seekSeconds(double seconds);
    // ADR-2239: the grid a seek replays on -- the entities, the signal pipeline and the routes' chains -- is the frame
    // rate the frames after it are played at. A render job plays at its own fps and says so before its first seek; an
    // engine nobody tells (the editor, live) keeps 60 Hz, the rate it plays at. Changing it drops the replay's
    // checkpoints (they were taken on the other grid).
    void setSeekFrameRate(double fps);
    [[nodiscard]] double seekStepSeconds() const { return seekStep_; }
    // ADR-3352: the most a seek may replay before its target, for a preview hours in. 0 (the default): everything from 0,
    // which is what makes a seek land where a play does. With a window the characters, the crowd, the signals and the
    // routes start that many seconds back, so what builds up over time is approximate there. A target inside the window
    // is exact.
    void setReplayWindow(double seconds) { replayWindow_ = seconds > 0.0 ? seconds : 0.0; }
    [[nodiscard]] double replayWindow() const { return replayWindow_; }
    // Asked at every step of a seek's replay: it can hold it, or stop it where it is, and says how far it is. A stopped one
    // is for an engine about to be thrown away (a cancelled render): what it holds then is no moment of the piece. Must
    // outlive the engine's seeks.
    void setReplayControl(core::ReplayControl* control) { replayControl_ = control; }
    // ADR-3354: this engine is worked by a thread that is not the window's. It then leaves the interface's latency log
    // alone, which is the window's thread's only.
    void setOffMainThread(bool on) { offMainThread_ = on; }
    // ADR-2393 (on ADR-2239): whether a seek's replay rebuilds route `r`'s chain (its source is a pure function of the
    // instant), so the route's value in the frames after a seek is the one a render from 0 has. A route this says no
    // to (a control, an entity, an envelope or a random source) is reset by the seek and keeps the statistical tier.
    [[nodiscard]] bool routeReplaysOnSeek(const params::ModRoute& r);
    // ADR-1168: replay the sources, the scene states and the routes from zero to `target` (seekSeconds calls it).
    void replayControl(double target, bool whole);
    [[nodiscard]] bool songAlone() const;
    [[nodiscard]] bool paletteRouted() const;
    [[nodiscard]] bool countsFromStart() const;
    void resetSources();

    // ---- the interactive seek (ADR-084's policy, applied to the playhead) ---------------------
    //
    // `seekSeconds` is the whole of it: the transport, the audio player, the modulator, the music
    // classifier, the director, the camera state, **the entity world re-simulated from
    // `target - 90 s` at a fixed 1/60 s step**, every rig reseeded, the event scheduler rebased.
    // On `glowmere-valley-2-multicam` that last item is 99.999% of the call and runs to seconds.
    //
    // A panel calling it from inside its own draw therefore holds the whole application for the
    // length of the re-simulation, and a drag asks for one per frame of the gesture -- of which
    // every one but the last is superseded before it finishes.
    //
    // `requestSeek` splits the two halves that were never actually one. The *cheap* half -- the
    // transport position and the timeline clock, which is what draws the playhead and what every
    // readout in the application means by "where are we" -- is applied immediately, on the calling
    // frame. The *expensive* half is recorded as outstanding and performed by
    // `serviceSeekRequest`, once, in a known place in the frame loop, at most once per frame and
    // deferred while the gesture is still moving.
    //
    // **What the UI reads while the work is outstanding**: the transport, exactly as it does now.
    // There is no second copy of the position, no snapshot, and nothing to keep in step -- the
    // requested position was already the authoritative answer to "where is the playhead" and the
    // re-simulation was always downstream of it. `seekPending()` says whether the world has caught
    // up, so an indicator can be honest about it rather than the editor pretending it has.
    //
    // No thread. The composition is not thread-safe, all GPU work in this application is the main
    // thread's, and ADR-084 §2 rejected threading a far smaller piece of this for those reasons.
    // Deferring work is not the same thing as moving it, and only one of the two needs a lock.
    void requestSeek(double seconds, bool gestureHeld);
    // Honours at most one outstanding request. `elapsedMs` is the frame's wall time, passed in
    // rather than read here so the policy stays a pure function of its inputs. Returns true when a
    // seek was performed.
    bool serviceSeekRequest(double elapsedMs);
    // True while a request has been taken and not yet evaluated: the playhead has moved and the
    // world has not. ADR-231's canvas indicator is the place this belongs.
    [[nodiscard]] bool seekPending() const { return seekPending_; }
    // Milliseconds. Zero means evaluate on the frame the request arrives, which is what this did
    // before and is what every non-live mode keeps. Set only by `installController` in
    // `EngineMode::Live`, exactly as `setInteractiveRebuildBudget` is -- a wall clock has no
    // business deciding what a deterministic render contains.
    void setInteractiveSeekBudget(double ms) { interactiveSeekBudgetMs_ = ms; }

    [[nodiscard]] bool isPlaying() const;
    // Where the sound is: in the song, or with an input open how much was captured, which goes on while the project is
    // stopped. Nothing a person reads as the playhead may ask this; that is `playheadSeconds()`.
    [[nodiscard]] double positionSeconds() const;
    // The playhead: the transport's own place in the project, still while it is stopped, whatever input is open.
    [[nodiscard]] double playheadSeconds() const { return transport_.positionSeconds(); }
    // The project's length: the longest of the audio, the baked sequence and the timeline. Not the
    // audio file's length -- `audioDurationSeconds()` is that, for the places that mean the file.
    [[nodiscard]] double durationSeconds() const;
    [[nodiscard]] double audioDurationSeconds() const;
    // The transport itself, for everything the five calls above do not cover: the loop, the rate,
    // frame stepping, the frame rate and the snapshot the UI draws from.
    [[nodiscard]] Transport& transport() { return transport_; }
    [[nodiscard]] const Transport& transport() const { return transport_; }
    // Re-reads the project's length and tempo into the transport. Called after anything that can
    // change either -- loading audio, baking a sequence, editing the timeline -- and once per
    // update, which is cheap and means nothing has to remember.
    void refreshTransport();
    // Frame stepping and beat stepping, here rather than on the transport because the beat grid is
    // the analysis's and the resynchronising a seek needs is the engine's.
    void stepFrames(std::int64_t frames);
    void stepBeats(int beats);
    // The next/previous beat boundary from the analyzed beat grid, or from the tempo when there is
    // no grid. Returns the position unchanged when there is neither.
    [[nodiscard]] double beatBoundary(double fromSeconds, int direction) const;
    // The next or previous marker on the sequence, skipping the `Beat` markers -- those are the beat
    // grid drawn on the strip, there are thousands of them, and "jump to the next marker" means the
    // next *place*, not the next beat. Returns the position unchanged when there is none that way.
    //
    // `sectionsOnly` narrows it to the `Section` markers: the structural landmarks, which is what
    // Shift+arrow means in Markers snap mode (ADR-357). A marker list is mostly cues, and skipping
    // to the next *section* is the coarser step in the same sense a bar is coarser than a beat.
    [[nodiscard]] double markerBoundary(double fromSeconds, int direction,
                                        bool sectionsOnly = false) const;
    // Falls back to every marker when `sectionsOnly` is asked for and the piece has no sections, so
    // the coarse key is never a dead one.
    void stepMarkers(int direction, bool sectionsOnly = false);
    void setVolume(float volume);
    [[nodiscard]] float volume() const;

    // Produces this frame's time. Live: audio position while playing; while parked, by the time policy
    // (ADR-2154): free-running under StoppedAmbient, held (deltaTime 0) under StoppedFrozen and Stepped.
    // Offline: the clock's own time, whatever the policy.
    FrameTime tick(FrameClock& clock);

    // Evaluates the pipeline for one frame: signals -> modulation -> scene.
    void update(const FrameTime& time);
    // ADR-2393: the part of `update` that decides the parameters a particle system's spawn count reads -- the audio and
    // stems, the control hub, the time signals, the cues, the sources, the scene states, the timeline's tracks and the
    // routes -- and nothing after it: no fields, entities, effects, flatten, camera or shader layers. A range render's spawn
    // pass walks every frame from 0 to the start, and the whole update is ~20 ms of that frame. Valid only where
    // `particleDriversAreLight()` says nothing the skipped half writes reaches those parameters.
    void updateDrivers(const FrameTime& time);
    // Whether `updateDrivers` leaves every particle system's rate, burst, lifetime and visibility exactly as `update` would:
    // a composition whose every system is a top-level particle node, no camera journey (visibility reads the camera), and no
    // route onto a particle system or a node's visibility that the seek's replay cannot rebuild (a control, an entity, a
    // random source) or that a spatial field scales. `why` names the first thing that is not, for the log.
    [[nodiscard]] bool particleDriversAreLight(std::string* why = nullptr);

    // The size the next frames will be rendered at, forwarded to the composition every update.
    // Terrain LOD is a screen-space decision (ADR-046) and a composition is authored without
    // knowing its window, so whoever owns the render target tells it. Callers that never set it
    // keep the composition's default reference viewport.
    void setViewport(std::uint32_t width, std::uint32_t height);

    // ---- accessors for UI / renderer / tests ----
    [[nodiscard]] const scene::Scene& scene() const { return controller_->scene(); }
    [[nodiscard]] const params::Palette& palette() const { return palette_; } // ADR-1043
    // ADR-3421: the chord being played (root -1 before any): the keys while one is held, else the song's notes.
    [[nodiscard]] const sonic::ChordListener& chord() const { return clock_.chord; }
    // The keyboard is heard for it though live input is off. No device is opened: these are the messages of the ports
    // that are open anyway.
    [[nodiscard]] bool chordHearsKeys() const {
        return !liveSonic_.running() && (mode_ == EngineMode::Live || takeRun_ != nullptr);
    }
    [[nodiscard]] bool chordPlayed() const { return chordFromKeys_; } // it came from the keys, and is nothing the project holds

    // ---- distance detail policy (ADR-186) ------------------------------------------------------
    //
    // What the procedural cull ladder, the rig pose rate and the entity world are allowed to drop
    // because it is far away. The default honours everything the scene authored, which is live
    // playback; an offline render lifts some or all of it. Written into the controller's scene at
    // the top of every `update`, so it survives a scene the controller rebuilds under it.
    void setDetailLimits(const scene::DetailLimits& limits) { detailLimits_ = limits; }
    // In front of an audience (LocalHost::setPerformanceMode): what can wait and would hold up a frame waits (ADR-3251).
    void setPerforming(bool on) { performing_ = on; }
    [[nodiscard]] bool performing() const { return performing_; }
    [[nodiscard]] const scene::DetailLimits& detailLimits() const { return detailLimits_; }
    [[nodiscard]] scene::SceneController& controller() { return *controller_; }
    // The orb preset when it is the active controller (nullptr otherwise).
    [[nodiscard]] scene::OrbScene* orbScene() { return dynamic_cast<scene::OrbScene*>(controller_.get()); }
    [[nodiscard]] scene::GltfScene* gltfScene() { return dynamic_cast<scene::GltfScene*>(controller_.get()); }
    [[nodiscard]] params::ParameterSet& params() { return params_; }
    [[nodiscard]] params::Modulator& modulator() { return modulator_; }
    [[nodiscard]] signals::SignalBus& signals() { return bus_; }
    [[nodiscard]] const signals::AudioSignals& audioSignals() const { return audioSignals_; }
    // The musical event signals (ADR-073): music.beat ... music.impact, and the classifier behind
    // them. Read it to ask *when* something fired; the bus clears event values at the end of every
    // update(), so polling the signals from outside the frame only ever sees zero.
    [[nodiscard]] const MusicRuntime& music() const { return clock_.music; }
    // ADR-1020: the Sonic Garden subsystem. Null when the project has no `sonic` block, and then it does nothing.
    [[nodiscard]] const sonic::SonicSetup* sonicSetup() const { return sonic_.get(); }
    // ADR-1084: the project's live quality hint (`live.qualityStrategy`): which lever the live ladder
    // gives up first. Data, read from the project, written back only when the project stated it.
    [[nodiscard]] LiveQualityStrategy liveQualityStrategy() const {
        return liveQualityStrategy_.value_or(LiveQualityStrategy::Balanced);
    }
    [[nodiscard]] bool liveQualityStrategyStated() const { return liveQualityStrategy_.has_value(); }
    void setLiveQualityStrategy(std::optional<LiveQualityStrategy> strategy) { liveQualityStrategy_ = strategy; }
    // ADR-1100: the rest of the project's live block (target, profile, minimum, priority, Optimize's ceilings). The
    // revision moves on every change, so the live loop can notice one without comparing every field each frame.
    [[nodiscard]] const LiveProjectSettings& liveSettings() const { return liveSettings_; }
    void setLiveSettings(LiveProjectSettings settings) {
        if (!(settings == liveSettings_)) {
            liveSettings_ = std::move(settings);
            ++liveSettingsRevision_;
        }
    }
    [[nodiscard]] std::uint64_t liveSettingsRevision() const { return liveSettingsRevision_; }
    // The runtime the bus is fed from: the live session's while live input is on, else the file walk's.
    [[nodiscard]] const sonic::SonicRuntime& sonicRuntime() const {
        return liveSonic_.running() ? liveSonic_.runtime() : clock_.sonic;
    }
    // The setup in force: the project's, or (live input with no `sonic` block) the default character.
    [[nodiscard]] const sonic::SonicSetup* activeSonicSetup() const {
        return sonic_ ? sonic_.get() : (liveSonic_.running() ? &liveDefaults_ : nullptr);
    }
    // Installs a `sonic` block (as a project's would be read, paths relative to `baseDir`), or removes the
    // subsystem with a null json. Analyses the loaded track's timbre when there is one.
    [[nodiscard]] Result<void> setSonic(const nlohmann::json& block, const std::filesystem::path& baseDir);
    // The effect triggers' clock, as the last effect update bound it (ADR-896: its Beat source
    // counts through `meter()`).
    [[nodiscard]] const world::TriggerClock& triggerClock() const { return triggerClock_; }
    [[nodiscard]] audio::AudioPlayer* player() { return player_.get(); }
    [[nodiscard]] analysis::AnalysisRunner* runner() { return runner_.get(); }
    [[nodiscard]] const analysis::AnalysisTrack* track() const { return track_.get(); }
    // The same track, shareable. A background job that reads it (the song-structure analysis,
    // ADR-216) has to survive the audio being replaced under it, and a raw pointer into something
    // `loadAudio` resets is a use-after-free waiting for a person to open two files quickly. Held
    // as a `shared_ptr` rather than copied into the job because an analyzed four-minute track is
    // tens of megabytes of spectra.
    [[nodiscard]] std::shared_ptr<const analysis::AnalysisTrack> trackShared() const { return track_; }
    // ADR-3200: what `trackShared()` was analysed from and how (ADR-3071's key; zero when the cache is off). A result
    // derived from the track is cached under a key built on this one.
    [[nodiscard]] const Hash128& trackKey() const { return trackKey_; }
    [[nodiscard]] const analysis::AnalysisFrame& latestFrame() const { return clock_.latest; }
    // ADR-3395: the sound at this frame's instant, for `audioWaveform`: the song's at the song position, a live input's
    // or a take's newest. Silence with neither.
    [[nodiscard]] const audio::WaveformWindow& waveform() const { return waveform_; }
    // ADR-1116: the audio history Spectrum and Onset fields read (null when there is no audio). The
    // whole analysed track when there is one -- offline, and live playback of a file -- else the live
    // input's rolling history.
    [[nodiscard]] std::shared_ptr<const spatial::AudioHistory> audioHistory() const { return audioHistory_; }
    [[nodiscard]] bool hasFrame() const { return clock_.hasFrame; }
    // ADR-870: the signal pipeline's carried state. For tests that compare a scrub with a play.
    [[nodiscard]] const SignalClock& signalClock() const { return clock_; }
    // True when a seek replays the signal bus: offline, with an analysed track. Live mode keeps a
    // null bus in its replay -- a live analysis thread, MIDI and OSC are not functions of time.
    [[nodiscard]] bool seekReplaysSignals() const;
    // ADR-1573: whether a seek must replay the control layer (ADR-1168) to land where a play does: the project has
    // scene states, or a route writes a source's own parameter (a macro knob `macros/<k>`, a source setting
    // `sources/<name>/...`). A source publishes from its parameters, so a route reading `macro.<k>` reads what the
    // routes into the knob wrote; only the control replay steps the sources, so without it such a route lands on
    // the knob's reset value on the seek's landing frame (and its chain, if it has one, from a reset state).
    [[nodiscard]] bool controlReplayNeeded() const;
    [[nodiscard]] const EngineStats& stats() const { return stats_; }

    // ADR-410. The renderer publishes what the temporal ring actually holds; the Engine carries it
    // so the frame-echo controls (World inspector, Environment) can say "settling -- 3 of 8 frames" without `ui/` reaching into a
    // renderer header. Set once a frame by whoever owns the SceneRenderer; default-constructed
    // (and therefore "complete", because nothing is needed) when nobody does.
    void setTemporalHistoryReport(const scene::TemporalHistoryReport& r) { temporalReport_ = r; }
    [[nodiscard]] const scene::TemporalHistoryReport& temporalHistoryReport() const { return temporalReport_; }
    [[nodiscard]] const analysis::AnalyzerConfig& analyzerConfig() const { return analyzerConfig_; }

    // Per-route "response" convenience used by the UI: amount of the route targeting `path`.
    [[nodiscard]] params::ModRoute* routeForTarget(const std::string& path);

private:
    // ---- the per-frame signal pipeline (ADR-870) ----
    // Each takes the clock and the bus it works on, so `update` (the live `clock_`/`bus_`) and a
    // seek's replay (`ReplaySignals`' own) run one implementation.
    void publishFrame(SignalClock& clock, signals::SignalBus& bus, const analysis::AnalysisFrame& frame) const;
    // Offline: consumes every analysis frame at or before `renderTime` into the classifier and
    // publishes the last, with the batch's onsets merged. True when a new frame was published.
    [[nodiscard]] bool consumeAnalysis(SignalClock& clock, signals::SignalBus& bus, double renderTime) const;
    // What the beat clock reads that is not carried state.
    struct ClockInputs {
        double bpm = 0.0;
        bool midi = false; // the MIDI clock owns phase and count (live only)
        double midiPhase = 0.0;
        std::uint32_t midiCount = 0;
        bool midiPulse = false;
        double position = 0.0;
        double duration = 0.0;
        bool playing = false;
        bool live = false;            // ADR-3359: `liveBeat` is the clock, and nothing else
        control::LiveBeatInput liveBeat;
    };
    // The time and beat signals of `time`, advancing the beat clock. Returns the beat pulse.
    bool advanceClock(SignalClock& clock, signals::SignalBus& bus, const FrameTime& time,
                      bool newAnalysisFrame, const ClockInputs& in) const;
    [[nodiscard]] std::pair<audio::TempoProvenance, double> resolvedTempo(const SignalClock& clock,
                                                                         bool midiActive) const;
    // The inputs a replayed signal is a function of, for the checkpoint key.
    [[nodiscard]] std::uint64_t replaySignalKey(bool playing) const;
    class ReplaySignals;
    void updateImpl(const FrameTime& time, bool driversOnly); // update() and updateDrivers()
    std::unique_ptr<ReplaySignals> replaySignals_;
    // The part of a seek that takes the characters, the scenarios and the camera's events to `seconds`.
    void replayComposition(double seconds, ReplaySignals* signalReplay);
    void replayRereadScene();
    void carryRouteStates(std::vector<params::ModRoute> before);
    bool rereadUnderPlayhead_ = false;
    // ADR-3249: as things ran and stood in the last frame before the scene was read again.
    struct BeforeReread {
        struct Drawn {
            std::vector<glm::mat4> palette;
            scene::Pose pose;
            double at = -1.0; // the second it was drawn for: one posed at a rate holds it for a few frames
        };
        double seconds = 0.0;
        std::vector<params::ModRoute> routes;
        std::map<std::string, Drawn> drawn; // by the rig's name
        std::vector<contact::Press> pressed; // what the plants leaned from
    };
    BeforeReread beforeReread_;
    // ADR-1998: the moving ground's music over the whole song, for the composition (`setTileMotionSeries`). Offline,
    // the routes on the ground's parameters are run once over the song on a fixed 60 Hz grid (a signal replay from
    // zero), their outputs recorded, and composed onto the parameters' bases and timeline keys; a route, a source, the
    // audio or the controls changed re-records, a base or a key changed only re-composes. Live: the composition reads
    // the live ground. Called before every frame's entity step and before a seek's replay.
    void refreshTileMotion();
    void refreshCrowdMotion();
    struct RouteRecord {
        std::uint64_t key = 0;
        double rate = 60.0;
        std::size_t samples = 0;
        std::vector<double> beats; // the musical position per sample (a beat-timed key's clock)
        struct Lane {
            std::size_t route = 0;     // index in the modulator's routes
            std::vector<float> output; // the route's output per sample (amount and gains applied)
            std::vector<float> depth;  // its depth per sample; empty = full depth
        };
        std::vector<Lane> lanes;
        std::vector<const params::IParameter*> recorded; // the parameters every route of which is recorded
    };
    RouteRecord routeRecord_;
    [[nodiscard]] const RouteRecord* ensureRouteRecord(const std::vector<params::IParameter*>& inputs, double duration);
    [[nodiscard]] std::vector<params::IParameter*> routeRecordTargets();
    [[nodiscard]] std::uint64_t recordedInputsKey(const RouteRecord& rec, const std::vector<params::IParameter*>& inputs) const;
    void composeRecordedSeries(const RouteRecord& rec, const std::vector<params::IParameter*>& inputs, std::uint64_t key,
                               scene::ParamSeries& series) const;
    std::uint64_t tileMotionComposedKey_ = 0;
    std::uint64_t crowdSeriesKey_ = 0;                    // ADR-2225: refreshCrowdMotion's last result
    const scene::Composition* crowdSeriesComp_ = nullptr;
    // Shared by loadComposition and setCompositionJson: detach, swap, attach, reapply.
    [[nodiscard]] Result<void> installComposition(std::unique_ptr<scene::Composition> composition);
    void installController(std::unique_ptr<scene::SceneController> controller);
    // ADR-2164: everything of `loadProject` after the checks -- the reset and the install. Fails only on what the
    // checks could not see; `loadProject` then falls back to `newProject()`.
    [[nodiscard]] Result<void> installProjectDocument(nlohmann::json& doc, const std::filesystem::path& path,
                                                      const std::function<void(int)>& stage,
                                                      const std::function<void()>& finishTimings);
    // ADR-2164: what `projectDocument` writes for a reference that did not resolve (unresolvedReferences()).
    [[nodiscard]] bool keptSceneInForce() const;
    [[nodiscard]] bool keptAudioInForce() const;
    [[nodiscard]] bool keptEnvironmentInForce() const;
    [[nodiscard]] nlohmann::json keptFileRef(const std::filesystem::path& file, const std::filesystem::path& dir) const;
    Result<void> reapplyEnvironment();
    void updateTimeSignals(const FrameTime& time, bool newAnalysisFrame);
    void addDefaultPostRoutes();
    void updateTimelineClock(const FrameTime& time);
    // Puts the audio device where the transport is. The one place that knows the rule: audio
    // follows, and it only follows at unit rate, because `AudioPlayer` has no rate control and a
    // silent device is honest where a resampled one would be a lie (see ADR-102).
    [[nodiscard]] Result<void> syncAudioToTransport(bool seekDevice);
    double audioRate_ = 1.0; // the speed it was last put there at
    // `seekSeconds`, with the player left where it is when it went there by itself (ADR-3525).
    void seekTo(double seconds, bool movePlayer);
    [[nodiscard]] std::optional<std::uint64_t> songWrap() const;
    void applyCues();
    // Logs (and records in projectWarnings()) every value a cue preset will overwrite that the
    // scene file or the project set to something else. Presets are meant to win; they are not
    // meant to win silently. Called once at the end of loadProject().
    void reportCuePresetOverrides();
    void detachSceneParameters(); // before params_.clear(): composition, shader layers, timeline
    void ensureControlSource();   // the "control" source exists in the rack and its channels are declared

    EngineMode mode_;
    scene::DetailLimits detailLimits_{}; // ADR-186; all limits honoured == live playback
    bool performing_ = false;
    params::ParameterSet params_;
    signals::SignalBus bus_;
    signals::AudioSignals audioSignals_;
    params::Modulator modulator_;
    signals::SourceRack sources_;
    params::PresetBank presets_;
    params::Timeline timeline_;
    RenderSettings render_;
    rendering::EditorDraft editorDraft_; // ADR-2203
    seq::TimelineGroups timelineGroups_;   // ADR-2900
    params::CreativeDirection creativeDirection_; // ADR-3203
    std::vector<params::PerformControl> performControls_; // ADR-3421
    params::ApprovedList approved_;               // ADR-3371
    std::uint64_t approvedChanges_ = 0;
    std::optional<music::SongAnswers> songAnalysis_; // ADR-3204
    music::SongProviders songProviders_;             // ADR-3204: empty slots until a host installs some
    mutable Hash128 songHash_;                       // ADR-3204: of audioFile_, when songHashRevision_ matches
    mutable std::uint64_t songHashRevision_ = ~std::uint64_t{0};
    mutable const void* songHashFile_ = nullptr;
    std::uint64_t timelineGroupsRevision_ = 0;
    // A block this build could not read (a later version, a hand edit gone wrong): written back unchanged until a
    // patch replaces it, so opening and saving a project never destroys it.
    nlohmann::json timelineGroupsUnread_;
    std::vector<std::string> timelineCollapsed_; // ADR-2900: editor.timeline.collapsed
    std::uint64_t timelineCollapsedRevision_ = 0;
    TimelineView timelineView_; // ADR-3010: editor.timeline.density, .trackDensity, .flat
    std::uint64_t timelineViewRevision_ = 0;
    std::optional<seq::TimelineGroups> timelineOrganiseMark_; // ADR-2973
    std::uint64_t sequenceRevision_ = 0;       // ADR-2900: bumped by every install and clear of the sequence
    PathTraceSettings pathTrace_;
    ControlHub controlHub_;
    nlohmann::json outputs_;
    TempoSource tempoSource_ = TempoSource::Analysis;
    bool midiClockActive_ = false;
    std::unique_ptr<audio::AudioInput> input_;
    // ADR-1521: after input_, so it is destroyed first: it reads the input's source streams.
    std::unique_ptr<analysis::ChannelAnalysis> channels_;
    std::vector<audio::InputSource> inputSources_;
    std::vector<std::uint32_t> inputMain_;
    [[nodiscard]] bool wantsMultichannelPath() const { return !inputSources_.empty() || !inputMain_.empty(); }
    std::vector<signals::StemSignals> inputSignals_;
    std::vector<analysis::LiveStemLatch> inputLatches_;
    std::vector<std::int64_t> inputLastFrame_; // sourceClockNs when each source last had a hop
    [[nodiscard]] std::int64_t sourceClockNs() const; // ADR-3338: the take's time while one plays
    TakeRun* takeRun_ = nullptr;
    void updateWaveform(double renderTime);
    audio::WaveformReader waveformReader_;
    audio::WaveformWindow waveform_;
    std::uint64_t waveformWritten_ = 0;    // the live history's length when it last grew...
    std::int64_t waveformGrewNs_ = 0;      // ...and when that was (sourceClockNs)
    std::function<void(double)> beforeFrame_; // ADR-3360: the rehearsal's notes for the frame at these seconds
    std::vector<std::uint8_t> inputActive_;
    std::vector<double> inputLatencyMs_;                 // a ring of the most recent onset latencies
    std::size_t inputLatencyNext_ = 0;
    std::chrono::steady_clock::time_point inputReportAt_{};
    double inputReportBusy_ = 0.0;
    void reportInputSources();
    void rebuildChannelAnalysis(const std::vector<std::string>& previousKeys);
    void watchInputDevice();
    std::string inputSelector_; // what useAudioInput was asked for, to reopen the same device on the other path
    std::chrono::steady_clock::time_point inputRetry_{};
    bool inputStopped_ = false; // the open input's device went away and its IO was stopped
    void publishInputSources();
    Result<void> adoptAudioInput(std::unique_ptr<audio::AudioInput> input);
    // What every block of the live input also goes to, the input opened after this call included.
    void setInputTap(audio::InputTap* tap);
    TakeRecorder* takeRecorder_ = nullptr;
    audio::InputTap* inputTap_ = nullptr;
    params::Parameter<float>* inputGain_ = nullptr;
    params::TimelineClock timelineClock_;
    params::Timeline::CueState cueState_;
    std::vector<std::string> cuePresetOverrides_;
    std::uint32_t viewportWidth_ = 0;   // 0 = never set; the composition keeps its own default
    std::uint32_t viewportHeight_ = 0;
    params::Preset cueFrom_;      // base values captured when the current cue started (morphs)
    bool cueApplied_ = false;     // the current cue's preset has been applied at full weight
    StateMachine states_;
    // ADR-1043: the project palette (empty unless the project has a "palette" block).
    params::Palette palette_;
    // ADR-3421: chord.*. With live input off the keys are heard by `chordKeys_`, a session without sound on its own clock.
    sonic::LiveSonic chordKeys_;
    const TakeRun* chordTake_ = nullptr;
    double chordSeconds_ = 0.0; // of the keys' clock, whichever session hears them
    double chordDelta_ = 0.0;   // since the frame before, on it
    double chordRender_ = std::numeric_limits<double>::quiet_NaN(); // the song's instant of the last step
    bool chordFromKeys_ = false;
    bool chordKeysHeld_ = false;
    void hearChordKeys();                 // before this frame's MIDI is drained
    void publishChord(double renderTime); // after notes.*, before the routes
    void hearSongChord(sonic::ChordListener& chord, signals::SignalBus& bus, double seconds, double dt) const; // one step
    void seekChord(double seconds);       // a seek that replays no signals
    std::size_t paletteReported_ = 0;
    std::vector<WorldMacro> worldMacros_;
    WorldDirector director_;
    std::vector<LookPreset> looks_;
    signals::SignalId stateProgressSignal_ = signals::kInvalidSignal; // "state.progress"
    signals::SignalId stateIndexSignal_ = signals::kInvalidSignal;    // "state.index"
    void applyWorldMacros();      // regenerates every world macro's routes (after load)
    void ensureMacroKnob(const std::string& knob, float defaultValue);
    shaders::ShaderLayerSet shaderLayers_;
    comp::LayerStack layers_;
    seq::Sequence sequence_;
    std::vector<std::string> sequenceTargets_;
    seq::InstallReport sequenceReport_;
    // ADR-896: the meter the installed sequence's Beat and Bar events were resolved with, and whether
    // it has any. `update` re-installs when the two differ, so pinning the meter in the Parameters
    // panel (or a new track's estimate) moves those events to where a render of the saved project
    // puts them. Never a real meter until the first install.
    analysis::Meter installedMeter_{0, 0, 0, 0};
    bool installedEventsUseMeter_ = false;
    seq::EventDispatcher sequenceEvents_;
    std::vector<seq::FiredEvent> firedEvents_;
    // ADR-216: hands this frame's EntityAction firings to the action system. Not a decision about
    // what a verb means -- `seq::actionFromEvent` owns that -- only about who to ask.
    void applySectionActions();
    // Event ids already complained about, so a table row that names a missing entity says so once
    // rather than sixty times a second.
    std::set<std::string> sectionActionProblems_;
    // ADR-824: the sequence events the composition applies itself as directives (by event index), so
    // `applySectionActions` does not give the same order a second time.
    std::set<std::size_t> directedEvents_;
    void installDirectives();
    void postCharacterEvents(); // ADR-828
    [[nodiscard]] Result<std::filesystem::path> pictureInProject(const std::filesystem::path& file) const; // ADR-3410
    void removeLayerParameters(); // drops "layers/*" from params_ (before a reload or a delete)
    scene::PostSettings post_;
    // ADR-702. `effects_` is the live set (authored + modulated) of every owner's effects;
    // `effectParams_` owns their `fx/<id>/...` parameters and is released wholesale;
    // `effectOrder_` is the evaluation order (render stage, priority, stack position), recomputed
    // only when the list changes so a frame allocates nothing; `effectStatus_` is the per-instance
    // report the panel reads; `shotSpans_` is the director's cut, for time gating.
    std::vector<world::EffectInstance> effects_;
    world::EffectParameters effectParams_;
    std::vector<std::uint32_t> effectOrder_;
    std::vector<world::EffectStatus> effectStatus_;
    std::vector<std::string> effectStatusReason_; // ADR-703, parallel to effectStatus_
    // ADR-562: the last reported dropped-media count, so the warning is once per change rather than
    // once per frame.
    std::uint32_t lastMediaDropped_ = 0;
    std::uint32_t lastEffectDropped_ = 0;
    // The aurora's spectrum, resolved each frame from the analysis frame every other consumer
    // reads. `kAuroraBands` entries; see `world/atmospherics.hpp` for why this one vector is not a
    // modulation route.
    std::array<float, world::kAuroraBands> auroraSpectrum_{};
    // §68. The scene's published spatial fields, rebuilt from scratch each frame by
    // `publishFields()` immediately before the atmospheric resolve reads it. A member rather than a
    // local so its storage is reused, and cleared-then-filled rather than updated in place so that
    // a field whose publisher went away this frame cannot linger as a name that still resolves.
    world::fields::FieldBus fieldBus_;
    // Names already reported as naming a field nobody publishes, so the log says it once per name
    // instead of sixty times a second. Cleared whenever the effect list changes.
    std::vector<std::string> reportedDeadFields_;
    std::vector<world::ShotSpan> shotSpans_;
    // ADR-947: `effectShots`' authored-cut spans and the camera track (plus scene generation and
    // continuous-take flag) they were derived from. Rebuilt on the first read after either changes.
    struct AuthoredCutCache {
        bool valid = false;
        std::uint64_t generation = 0;
        bool continuousTake = false;
        scene::CameraDirection direction;
        std::vector<world::ShotSpan> spans;
    };
    mutable AuthoredCutCache authoredCut_;
    ParkedDirectorsCut parkedCut_;      // ADR-582: the steering half of a cut, kept while parked
    std::uint64_t sceneGeneration_ = 0; // ADR-582: see sceneGeneration()
    std::uint64_t projectGeneration_ = 0; // ADR-1390: see projectGeneration()
    std::uint64_t midiKeySceneGeneration_ = ~0ull;   // ADR-1700: the generations the hub's scene key was taken at
    std::uint64_t midiKeyProjectGeneration_ = ~0ull;
    AutoDirectorSettings autoDirector_; // ADR-225: saved with the project, read by the host
    std::vector<directing::Plan> directingPlans_;           // ADR-755
    std::vector<nlohmann::json> unreadableDirectingPlans_;  // ...kept verbatim, written back
    std::vector<directing::EvaluationReport> directingEvaluations_; // ADR-931
    SongPlan songPlan_;                 // ADR-249: the same, for Song Mode's authored intents
    std::uint32_t lastWaveCount_ = 0;
    std::uint32_t lastAtmosphericCount_ = 0;
    // ADR-702: the one evaluator. Applies the parameters to the live list, builds the one context,
    // and asks each render stage's builder for its contribution, walking `effectOrder_`.
    //
    // Wave 2 (rendering-architecture §3): called twice a frame, one evaluator with two call sites.
    // `BeforeScene` runs ahead of the flatten and evaluates only the Geometry stage (XFORM offsets,
    // which the Composition composes into its nodes); `AfterScene` runs every other stage against
    // the flattened scene, as it always did. No instance is evaluated twice.
    enum class EffectPhase : std::uint8_t { BeforeScene, AfterScene };
    void updateEffects(EffectPhase phase);
    // The one context builder, for both phases. `scene` is null before the flatten: a Geometry type
    // may not read this frame's drawn transforms, which do not exist yet.
    [[nodiscard]] world::EffectContext effectContext(const world::EffectSceneQuery* scene) const;
    // Wave 2: the Geometry stage's frame (XFORM), read by the Composition's flatten.
    world::TransformFrame transformFrame_;
    // Re-registers parameters and recomputes the order and the status table for `effects_`.
    void installEffects();
    // Which owners exist in this scene, for `EffectStatus::Orphaned`.
    [[nodiscard]] bool effectOwnerExists(const world::EffectOwner& owner) const;
    // §68. Fills `fieldBus_` with everything this scene publishes: the world's wind, and one field
    // per live vortex effect. Called from `updateEffects` before the resolve.
    void publishFields();
    void updateAuroraSpectrum();
    [[nodiscard]] glm::vec3 cameraVelocityOnTimeline() const;
    // ---- ADR-703: HIST and the entity-derived signals ---------------------------------------------
    //
    // `historyBank_` is owned here and recorded by the composition (after each played frame, and by
    // the seek replay). `refreshHistorySubscriptions` decides who is recorded -- the entity owners
    // of every type that reads its owner's motion, and every entity a route reads the signals of --
    // and declares their `entity.<name>.*` signals; it runs from `rebind`, which follows every change
    // to the effect list or the routes. `publishEntitySignals` writes them, before the routes run,
    // from the last completed step.
    world::HistoryBank historyBank_;
    // Wave 2 (TRIGGER): the event clock every effect's `lastTriggers` reads, bound to this frame's
    // track, markers and history in `effectContext` (mutable: binding is bookkeeping, not state an
    // effect reads back).
    mutable world::TriggerClock triggerClock_;
    sonic::SignalEventDeriver signalDeriver_;   // ADR-1061: a file's Signal-trigger events, derived from the piece
    std::uint64_t signalTriggerKey_ = 0;
    void serviceSignalTriggers();
    sonic::ResponseControls responseControls_; // ADR-1062: `sonic/response/*`, read each frame
    void syncResponseControls();
    mutable analysis::LiveEventLatch liveLatch_; // ADR-1060: a live event carried onto several frames fires once
    std::unique_ptr<world::HistoryAutomation> historyAutomation_;
    const scene::Composition* historyComposition_ = nullptr;
    struct EntitySignalIds {
        std::size_t ring = 0;
        std::array<signals::SignalId, 6> ids{}; // in `world::kEntitySignalLeaves` order
    };
    std::vector<EntitySignalIds> entitySignals_;
    // ADR-930: one bus event per beat of every staging scenario, "<scenario>/<beat>" -- a set
    // piece's "setpiece/<id>/beam" among them -- fired on the frame after the beat was entered, from
    // the entity world's event record (which a seek replays), so a route can key on a set piece.
    std::vector<std::pair<std::string, signals::SignalId>> stagingSignals_;
    double stagingStep_ = 1.0 / 60.0; // the last step taken; a seek resets it to the replay's grid
    double seekRate_ = 60.0;          // the same grid as a rate: instants are k / rate, the film's spelling (ADR-2383)
    double replayWindow_ = 0.0;       // ADR-3352
    core::ReplayControl* replayControl_ = nullptr;
    bool offMainThread_ = false;
    // The first of the frames 0..last, at `rate` a second, that a replay to `last` runs.
    [[nodiscard]] std::uint64_t firstReplayed(std::uint64_t last, double rate) const {
        const auto most = static_cast<std::uint64_t>(replayWindow_ * rate + 0.5);
        return replayWindow_ > 0.0 && last > most ? last - most : 0;
    }
    double seekStep_ = 1.0 / 60.0;    // ADR-2239: the seek replay's grid (setSeekFrameRate)
    // ADR-3238: the events the scene's contact rules send, published as the staging beats are.
    struct ContactSignalId {
        std::string name;
        signals::SignalId id = signals::kInvalidSignal;
    };
    std::vector<ContactSignalId> contactSignals_;
    std::uint64_t contactSignalsRevision_ = ~std::uint64_t{0}; // of those the trigger clock has
    void declareContactSignals();
    // What the step before `renderTime` touched, by signal, and the hardest of it.
    [[nodiscard]] std::vector<std::pair<signals::SignalId, float>> contactEventsBefore(double renderTime, double step);
    // ADR-3256: the hits of `response.*` that the project's feeds take from contacts: the signal each hit class (low, onset)
    // follows, empty for one that the sound drives.
    std::array<std::string, audio::kFeedHitNames.size()> contactFeeds_;
    std::array<signals::SignalId, audio::kFeedHitNames.size()> contactFeedHits_{signals::kInvalidSignal, signals::kInvalidSignal};
    std::array<signals::SignalId, audio::kFeedHitNames.size()> contactFeedEnvs_{signals::kInvalidSignal, signals::kInvalidSignal};
    [[nodiscard]] std::string contactFeedOf(std::size_t hit) const; // what the feeds name, when a rule sends it
    [[nodiscard]] int feedElsewhere(std::size_t hit) const;         // the routing of a class: elsewhere, or the mix
    void publishContactFeeds(signals::SignalBus& bus, double renderTime, double step);
    void restartLiveFeeds();
    void declareStagingSignals();
    void publishStagingSignals(const FrameTime& time);
    [[nodiscard]] std::vector<signals::SignalId> stagingEventsBefore(double renderTime, double step) const;
    signals::SignalId cameraSpeedSignal_ = signals::kInvalidSignal;
    void refreshHistorySubscriptions();
    void publishEntitySignals();
    void recordHistory();
    // ADR-912: the cuts a composition cannot see. A baked sequence cuts the main camera with a
    // millisecond ramp between two keys, and a hand-keyed rig can step; either is a jump in the
    // timeline driving the camera on screen, and the timeline is the engine's. After each update,
    // the active camera's pose tracks are asked whether they jumped between the previous update's
    // second and this one's, and a jump is marked as a cut on the composition. NaN after a seek,
    // which the renderer treats as a discontinuity of its own.
    double cutScanFrom_ = std::numeric_limits<double>::quiet_NaN();
    void markKeyedCameraCut();
    scene::PostParameters postParams_;
    // ADR-410. Registered beside the post parameters and applied beside them, because the failure
    // this repo keeps paying for is a system that is built, tested and unreachable: a parameter
    // nothing registers is a parameter no panel can draw and no project can keep.
    scene::TemporalSettings temporal_;
    scene::TemporalParameters temporalParams_;
    scene::TemporalHistoryReport temporalReport_;
    scene::LensSettings lens_;
    scene::ExposureSettings exposure_;
    scene::FocusSettings focus_;
    scene::CameraParameters cameraParams_;
    scene::FocusState focusState_;
    bool cameraStateReset_ = true; // forwarded to the post chain as PostSettings::exposureReset
    TimeSignals timeSignals_;
    // ADR-896: the meter's settings. The parameters are what the UI and the project file see; the
    // struct holds their values across a parameter-set clear (a scene swap re-registers them).
    MeterSettings meterSettings_;
    params::Parameter<int>* bar1BeatParam_ = nullptr;
    params::Parameter<int>* phraseBarsParam_ = nullptr;
    params::Parameter<int>* sectionPhrasesParam_ = nullptr;
    void registerMeterParameters();
    // `meter()` and `meterSource()` in one pass, so the two cannot disagree about where a field came
    // from. `source` may be null.
    [[nodiscard]] analysis::Meter resolveMeter(MeterSource* source) const;
    signals::SourceContext sourceContext_;
    assets::AssetRegistry registry_;
    std::unique_ptr<scene::SceneController> controller_;
    std::filesystem::path environmentPath_;
    project_use::OpenPath compositionPath_;
    project_use::OpenPath projectPath_;
    FolderWatch projectHome_; // ADR-3414: its folder, wherever it goes
    std::string followsWhen_;
    std::vector<FolderMove> followedRenames_;
    [[nodiscard]] std::filesystem::path renamedTo() const;
    // The session's files under `now` instead of the project's folder. Returned: how to go back.
    [[nodiscard]] std::function<void()> moveSessionTo(const std::filesystem::path& now, bool* namesChanged);
    void setProjectPath(const std::filesystem::path& path);
    [[nodiscard]] std::filesystem::path projectHome() const;
    // ADR-440. `projectBaseline_` is the document a save would have written at the moment this
    // project last agreed with the disk; `projectBaselineValid_` is false only before the first
    // load or save, when there is nothing to compare against and nothing to lose.
    nlohmann::json projectBaseline_;
    bool projectBaselineValid_ = false;
    // ADR-2132. `parameterBasis_`: see parameterBasis(). `projectExtras_`: the loaded document's top-level keys this
    // build does not read (`sonicScene`, `_note`, a later build's block), written back verbatim by every save.
    params::ParameterBasis parameterBasis_;
    RebuildMark rebuildMark_;
    nlohmann::json projectExtras_ = nlohmann::json::object();
    // A new document (a scene opened on its own, a new composition, a new project): no loaded block, no extras, and
    // every parameter's origin is its value now.
    void resetProjectBasis();
    // ADR-3339: loads the project as it is now again, from a copy written to `scratch`, so that everything that ran is
    // forgotten and nothing that was set is. It stays the same document: its path, its scene file and what was unsaved.
    [[nodiscard]] Result<void> reloadCurrentProject(const std::filesystem::path& scratch);
    void captureParameterOrigins();
    // Post, temporal and camera settings stay on screen when the scene is replaced, so their value then is not the
    // scene's. What the scene owns of them is their default, or what its own post block names.
    void captureSceneOwnedOrigins();
    std::uint64_t originsPinnedAt_ = 0; // ADR-3244: ParameterSet::registrations() when every parameter last had an origin
    // ADR-2154.
    ProjectRevisions revisions_;
    std::uint64_t nextRevision_ = 1;
    std::uint64_t transactionEdits_ = 0;
    std::uint64_t unrecordedEpoch_ = 0;
    void resetProjectRevisions();
    TimePolicy timePolicy_ = TimePolicy::StoppedAmbient; // the constructor sets Offline for an Offline engine
    std::uint64_t steppedFrame_ = 0;
    // ADR-2179: the revision and stepped frame `settle` last evaluated (and whether it ever did).
    bool settledOnce_ = false;
    std::uint64_t settledRevision_ = 0;
    std::uint64_t settledFrame_ = 0;
    // Appends to projectWarnings_ if it is not already there. Unresolved bindings are re-reported
    // on every rebind, and a warning list that grew a duplicate per scene swap would stop being
    // read.
    void noteBindingProblem(std::string message);
    std::vector<std::string> projectWarnings_;
    std::string projectSceneError_;
    // ADR-2164: the references the open project names that did not resolve, as the document had them. `dir` is
    // the folder their relative paths are relative to; a save elsewhere rebases them. Each whole-reference record
    // (scene, audio, environment) is in force only while the engine still holds what the load left there -- the
    // generations say so -- and the per-file ones (clips, stems, shaders) while that file is still listed and
    // still missing.
    struct KeptReferences {
        std::filesystem::path dir;
        std::vector<UnresolvedReference> list;
        std::optional<nlohmann::json> scene;            // `assets.scene` as read
        nlohmann::json sceneKeys = nlohmann::json::object(); // the scene's own top-level keys the document had
        std::uint64_t sceneGeneration = 0;
        std::optional<nlohmann::json> audio;            // `assets.audio` or `assets.audioClips` as read
        std::string audioKey;
        std::uint64_t audioGeneration = 0;
        std::optional<nlohmann::json> environment;      // `assets.environment` as read
        std::filesystem::path environmentAtLoad;
        std::map<std::string, nlohmann::json> files;    // a clip's or stem's resolved file -> its reference as read
        std::vector<std::pair<std::size_t, nlohmann::json>> shaders; // index in `shaders` -> the entry as read
        std::vector<std::string> shaderFiles;           // their resolved paths
    };
    KeptReferences kept_;
    // ADR-3500. Null for the person's own project, and then nothing below is used.
    arrival::Ref arrival_;
    std::optional<std::pair<std::filesystem::path, arrival::Ref>> arrivedAhead_; // what the background open worked out
    std::map<std::string, std::string> shaderProblems_;                          // the file -> why it is not installed
    std::string sendingHeld_;                                                    // "host:port"
    std::future<void> remembering_;
    void rememberArrival();
    // ADR-2170: a document edit of the composition since its file was read or written (sceneDocumentEdited()).
    struct SceneDocumentEdit {
        bool active = false;
        std::uint64_t projectGeneration = 0;
        nlohmann::json before; // the composition's document when the first edit since then was made
        // ADR-3276: nodes of the scene file taken out since, as they were (null: before this session). The project
        // records them by name, so another node that takes such a name would reopen as the file's.
        std::map<std::string, nlohmann::json> removed;
    };
    SceneDocumentEdit sceneEdit_;
    // Which project is open and what has been done to it: what a take that switches projects comes back to.
    struct ProjectPlace {
        std::filesystem::path project;
        std::filesystem::path composition;
        SceneDocumentEdit sceneEdit;
        bool editedThisDocument = false;
        nlohmann::json baseline;
        bool baselineValid = false;
        params::ParameterBasis basis;
        ProjectRevisions revisions;
    };
    [[nodiscard]] ProjectPlace projectPlace() const;
    // Loads `copy` (written by `writeProjectCopy` at that place) and is at `place` again.
    [[nodiscard]] Result<void> returnTo(const ProjectPlace& place, const std::filesystem::path& copy);
    bool sceneFileAhead_ = false; // ADR-3351: an autosave wrote the scene file, so a save must write it again
    std::shared_ptr<FileGuard> fileGuard_ = std::make_shared<FileGuard>();
    // ADR-3278: why a project saved now would not find its scene (the file is gone, or is not one); empty when it would.
    [[nodiscard]] std::string sceneFileProblem() const;
    // ADR-3278: the folders this session's scene was written from before a save moved it, with where each file it named
    // is now. An undo or a restore puts back names written against those folders.
    struct MovedScene {
        std::uint64_t projectGeneration = 0;
        std::filesystem::path base;
        std::filesystem::path folder;
        std::map<std::filesystem::path, std::filesystem::path> placed;
        FolderMove whole; // ADR-3414: the project's folder itself was renamed or moved
    };
    std::vector<MovedScene> movedScenes_;
    // ADR-3278: what a Save As that fails late puts back.
    struct SessionFiles;
    [[nodiscard]] SessionFiles sessionFiles();
    void restoreSessionFiles(SessionFiles&& files, bool rebuilt);
    // The composition read again from `document`, with the parameter values given; the routes stay and are bound again.
    [[nodiscard]] Result<void> rebuildScene(const nlohmann::json& document, const nlohmann::json& overrides);
    // ADR-3276: the scene file now holds the values the parameters have.
    void sceneHoldsItsValues();
    // ADR-3276: what the timeline's cues and the scene states have written over as the piece plays. A document is written
    // under a `RunWrites::Authored`.
    params::RunWrites runWrites_;
    params::PerformanceLayer performance_; // ADR-3342
    PlayedApart playedApart_;
    std::unique_ptr<SeenCopy> seen_;
    bool personReading_ = false;
    // Apart, and anything live has ever reached the engine. Wider than playingHeard: it decides what a scene state
    // may write to the project, where a one-frame trigger counts.
    [[nodiscard]] bool liveReachesPiece() const;
    std::optional<std::shared_future<void>> seenPending_;
    std::optional<std::uint64_t> seenOwedSince_;
    void startSeenCopy(bool current);
    bool agentWriter_ = false;
    bool agentTransaction_ = false;
    std::optional<std::chrono::steady_clock::time_point> agentCall_;
    double agentQuietSeconds_ = 30.0;
    std::size_t heldBack_ = 0;
    struct PendingSave;
    std::shared_ptr<PendingSave> pendingSave_;
    // saveComposition with the writing given to `write`: the same rebasing and the same adoption either way.
    [[nodiscard]] Result<void> saveCompositionThrough(const std::filesystem::path& path,
                                                      const std::function<Result<void>(const scene::Composition&)>& write);
    // `projectDocument`'s body; `forCopy` is writeProjectCopy's: a scene edited as a document is carried inline,
    // with the folder its relative paths resolve against (`assets.scene.base`), instead of by its stale file.
    // With `live`, the scene comparison is left to the caller: its live side is put there and no scene file is read.
    // `sceneInline`: carry the live scene whole instead of by its file and the differences from it, which costs reading
    // and parsing that file (ADR-3342: the copy taken on the frame thread).
    [[nodiscard]] nlohmann::json projectDocumentImpl(const std::filesystem::path& path, bool forCopy,
                                                     SceneLive* live = nullptr, bool sceneInline = false);
    std::uint64_t audioGeneration_ = 0; // ADR-2164: bumped whenever the audio arrangement is replaced
    // ADR-902. At the end of a project load: every dead or hazardous route, track and effect,
    // logged once (the modulator's log-once set, shared with its bind), and every dead one added to
    // projectWarnings_ -- a binding that does nothing belongs where a person looks.
    void reportRouteLiveness();
    // False while a project is loading: the scene the facts would read is half-built, so a bind in
    // the middle of a load checks routes against the bus and parameters alone.
    bool livenessReady_ = true;
    LoadReporter loadReporter_;
    std::vector<std::pair<std::string, double>> loadTimings_;

    // Installs a decoded buffer as *the* audio: the player's source, the analysis runner, the
    // offline analysis track and `audioFile_`. The one place that does it, so `loadAudio` and a
    // re-mix of the arrangement cannot drift apart. A buffer with no frames means "no audio".
    [[nodiscard]] Result<void> installAudio(std::shared_ptr<const audio::AudioFile> file);

    std::shared_ptr<ContactScans> contactScans_;
    std::unique_ptr<OfflineWorker> offlineWorker_; // ADR-3356
    std::uint64_t audioLeftAt_ = 0; // `audioRevision_` before a take played, and after the same audio was back
    std::uint64_t audioBackAt_ = 0;
    bool takeReplaying_ = false;
    std::vector<audio::AudioClip> audioClips_;
    std::uint64_t audioRevision_ = 1;
    // ADR-1520: the analysis stems, their bus ids (parallel to stems_), and every stem vocabulary ever declared and no
    // longer in the list (published inactive once when it left: the bus cannot undeclare a name).
    std::vector<StemState> stems_;
    std::vector<std::future<void>> hashWarm_; // ADR-3070
    audio::StemSetCheck stemSet_; // ADR-1632
    std::vector<signals::StemSignals> stemSignals_;
    std::uint64_t stemsRevision_ = 1;
    double stemPreviousSeconds_ = -1.0; // the last instant the stems were published at (-1: none, or a jump since)
    void refreshStemMixDiagnostics();
    // ---- feeds (ADR-1580/1581) ----
    audio::Feeds feeds_;
    analysis::TrackedGrid grid_;                 // the beat clock's grid (the mix's unless feeds.beat names a stem)
    std::vector<std::uint32_t> gridBeatCount_;   // beats landed at each mix frame, when the grid is a stem's (music.*)
    std::uint64_t feedsRevision_ = 1;
    bool feedsQuiet_ = false; // a project is loading: its stems may not be there yet, so nothing is said
    // Rebuilds the grid and the Sonic setup's per-frame response feed from the feeds, the stems and the track. Called
    // whenever any of them changes.
    void rebuildFeeds();
    // music.* reads the beat of a mix frame from the grid when the grid is a stem's (`nullptr`: the frame's own).
    [[nodiscard]] std::optional<app::MusicRuntime::BeatFields> gridBeatAt(std::size_t frameIndex) const;
    // Live (ADR-1580/1581): the fed input sources' feeds for the live Sonic step, and the beat feed's source's tracker.
    std::unique_ptr<analysis::LiveFeedMixer> liveFeeds_;
    // The stems at `to` onto `bus` (the engine's own, or a seek replay's engine-shaped scratch bus), events since `from`;
    // then the role aliases (publishRoles).
    void publishStems(signals::SignalBus& bus, double from, double to) const;
    // ---- roles (ADR-1630) ----
    // Whether `feeds` feeds any part of the response from the source of `key` and `role` (by key or by role).
    [[nodiscard]] static bool fedForResponse(const audio::Feeds& feeds, const std::string& key, audio::SourceRole role);
    // Whether a stem runs the hits tier: a drums stem always (ADR-1630), any stem a response feed names (ADR-1580).
    [[nodiscard]] bool stemHitsTier(const audio::StemSource& stem) const;
    // Declares `role.<role>.*` once (a source of the role exists); it stays declared (the bus cannot undeclare).
    void declareRole(audio::SourceRole role);
    // `role.<role>.*` onto `bus`: the first active source of each declared role (inputs while open, then stems).
    void publishRoles(signals::SignalBus& bus) const;
    std::array<std::optional<signals::StemSignals>, audio::kSourceRoleCount> roleSignals_{};
    // ADR-1116: see audioHistory(). Rebuilt when audioRevision_ moves; the live feed only without a track.
    void updateAudioHistory(bool newFrame);
    std::shared_ptr<spatial::AudioHistory> audioHistory_; // heard through the Response controls (ADR-1361)
    std::uint64_t audioHistoryRevision_ = 0;
    std::uint64_t audioHistoryFeeds_ = 0; // ADR-1631: the feeds revision the history was built under
    std::unique_ptr<analysis::LiveAudioHistoryFeed> liveAudioFeed_;
    // ADR-1631: live, the input sources (index, -1 the mix) the history's rows and onsets come from, the spectrum
    // source's newest row and the onset source's onsets since the last history row.
    std::pair<int, int> liveHistorySources_{-1, -1};
    std::array<float, spatial::kAudioBins> liveHistoryRow_{};
    std::array<float, 3> liveHistoryPending_{};
    audio::ClipSources clipSources_;
    audio::MixReport audioMix_;
    // Embedded Tempo, captured when the arrangement's sources were loaded. Not derived from
    // `audioFile_`: that is a mixdown with no container to read (ADR-394).
    audio::AudioTempo embeddedTempo_;
    // The artist's tempo. Persisted; `available` false means "not overridden", which is not the
    // same as 0 bpm.
    audio::AudioTempo tempoOverride_;
    int pendingBeatMark_ = -1; // ADR-3359: taken by the next frame's clock
    std::vector<double> taps_; // the latest taps of the run, up to 8
    int tapBeats_ = 0;         // taps since the run's first
    std::optional<double> beatAnchor_; // ADR-1783
    Transport transport_;
    // The interactive seek's outstanding request. See `requestSeek`.
    double seekRequestSeconds_ = 0.0;
    double seekEvaluatedSeconds_ = 0.0;
    bool seekPending_ = false;
    bool seekGestureHeld_ = false;
    double interactiveSeekBudgetMs_ = 0.0;
    // The ceiling on one seek's re-simulation, in body-steps (`entity::SeekBudget`). 0 = none,
    // which is what every non-live mode keeps.
    std::uint64_t seekBodyStepBudget_ = 0;
    scene::RebuildDeferral seekDeferral_;
    // What the audio player was last told to do, so the engine can tell whether the device needs
    // starting, stopping or seeking this frame without asking it every frame.
    bool audioFollowing_ = false;
    std::shared_ptr<const audio::AudioFile> audioFile_;
    // The song while a live input is open: what `audioFile_` and its analysis were, kept so closing the input costs no
    // second analysis.
    struct HeldSong {
        std::shared_ptr<const audio::AudioFile> file;
        std::shared_ptr<analysis::AnalysisTrack> track;
        Hash128 trackKey;
        audio::AudioTempo embeddedTempo;
    };
    std::optional<HeldSong> heldSong_;
    void setSongAside();
    void restoreSong();
    std::filesystem::path audioPath_;
    analysis::AnalyzerConfig analyzerConfig_;
    std::unique_ptr<audio::AudioPlayer> player_;
    // ADR-1025: the live timbre stage the runner feeds. Declared before `runner_` so it outlives it.
    std::unique_ptr<sonic::LiveTimbre> liveTimbre_;
    std::unique_ptr<analysis::AnalysisRunner> runner_;
    std::shared_ptr<analysis::AnalysisTrack> track_;
    Hash128 trackKey_; // ADR-3071: the analysis cache's key for track_ (zero: not cached)
    SignalClock clock_; // ADR-870: the live signal pipeline's carried state
    // ADR-1020: the Sonic Garden's setup (character spec, notes, timbre track) and the audio it analysed.
    std::shared_ptr<sonic::SonicSetup> sonic_;
    std::optional<LiveQualityStrategy> liveQualityStrategy_; // ADR-1084
    // ADR-2770: a render's own camera move, pinned by `pinCamera`: where the range starts and how long it is, which
    // `updateImpl` turns into the editor viewpoint for each frame. Engine state only; never saved with a project.
    struct CameraMoveRun {
        scene::CameraMove move;
        double startSeconds = 0.0;
        double durationSeconds = 0.0;
    };
    std::optional<CameraMoveRun> cameraMove_;
    // ADR-2397: the per-block writers and installers `projectDocument`, `loadProject` and the block API share.
    [[nodiscard]] nlohmann::json liveBlockJson() const;
    // ADR-3320: the "sonic" block as a save writes it (null when the project has none), and its installer. A change of
    // `sonic.live` switches live input to match in a live engine.
    [[nodiscard]] nlohmann::json sonicBlockJson(const std::filesystem::path& dir) const;
    [[nodiscard]] Result<void> applySonicBlock(const nlohmann::json& value, const std::filesystem::path& dir);
    [[nodiscard]] nlohmann::json transportBlockJson() const;
    void applyTransportBlock(const nlohmann::json* block);
    [[nodiscard]] nlohmann::json audioAssetsJson(const std::filesystem::path& dir) const;
    [[nodiscard]] nlohmann::json stemsJson(const std::filesystem::path& dir) const;
    [[nodiscard]] nlohmann::json shotSpansJson() const;
    [[nodiscard]] Result<void> applyProjectBlock(std::string_view key, const nlohmann::json& value,
                                                 BlockFiles files = BlockFiles::Found);
    // ADR-3345: puts each surface shader on the parts of the scene it names, every frame after the scene is final.
    void applySurfaceShaders();
    bool surfaceShadersApplied_ = false;
    // ADR-3186: the "shaders" block (app/engine_shader_block.cpp): the layers in order, each {name, path, stage,
    // enabled, values}, `values` its inputs' base values so an undo of a removal brings them back. Installed in place:
    // a layer that stays keeps its parameters (and the routes on them).
    [[nodiscard]] nlohmann::json compositionBlockJson() const; // ADR-3393: src/app/engine_text_block.cpp
    [[nodiscard]] Result<void> checkCompositionBlock(const nlohmann::json& value) const;
    [[nodiscard]] Result<void> applyCompositionBlock(const nlohmann::json& value);
    [[nodiscard]] nlohmann::json shadersBlockJson(const std::filesystem::path& dir) const;
    [[nodiscard]] Result<void> checkShadersBlock(const nlohmann::json& value, const std::filesystem::path& dir) const;
    [[nodiscard]] Result<void> applyShadersBlock(const nlohmann::json& value, const std::filesystem::path& dir);

    LiveProjectSettings liveSettings_;                        // ADR-1100
    std::uint64_t liveSettingsRevision_ = 0;
    std::uint64_t sonicRevision_ = 0;
    void refreshSonicTimbre();
    // ADR-1025: live Sonic input.
    sonic::LiveSonic liveSonic_;
    bool liveSonicFromEdit_ = false; // ADR-3320
    ShowReaction showReaction_ = ShowReaction::None; // ADR-3444
    bool liveForced_ = false;                        // ADR-3444: --live
    sonic::SonicSetup liveDefaults_;  // the character when live input runs under a project with no `sonic` block
    double liveFrameSeconds_ = 0.0;
    std::uint64_t liveFrameNs_ = 0;
    bool keepFrameEvents_ = false;   // ADR-1605
    std::vector<float> frameEvents_; // ADR-1605
    // Starts the runner just built, with the live timbre tap installed (live mode).
    void startRunner();
    double lastRenderTime_ = 0.0;
    EngineStats stats_;
};

} // namespace avgen::app
