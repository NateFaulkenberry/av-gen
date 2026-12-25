#pragma once

// What an operation changed, measured rather than recorded, as one undoable command (ADR-752).
//
// Three kinds of caller make many changes the editor did not watch happen: an AI task (dozens of
// tool calls over many frames), the Director applying a compiled plan (a sequence, a camera, keys at
// once), and a script. None of them should have to describe their own edit gesture by gesture --
// that is the design `EditHistoryTransactionSink` already chose for parameters ("capture at the
// start, compare at the end, push once"), and this is that design extended to every domain the
// Director writes, so there is exactly one definition of "what did this operation change":
//
//   parameters       base values of every parameter that existed at `begin` and still does, as authored: never what a
//                    cue, a scene state, a look or a scenario had written at that moment of the piece (ADR-3276)
//   sequence         the whole `seq::Sequence` (shots, actors, cues, markers, events, tracks)
//   cameras          the camera collection and camera track, rigs carrying their current bases
//   automation       the author timeline (tracks, keys, cues), the modulation routes and (ADR-924) the
//                    modulation sources with their parameter bases, which a plan's routes can add
//   nodes            nodes the operation added (undo detaches them), nodes it deleted (ADR-3242: as the scene file
//                    writes them, with their place and their parameters' values) and parent changes
//   scene            ADR-3242: every other key of the scene file that differs, and the nodes whose contents do. The
//                    whole file is compared, so a key added to the scene format is undoable without a line here
//   plans            the project's Director Plans (ADR-755), so provenance and content undo together
//   effects          the effect list (ADR-702), every owner's, with the sliders' bases captured
//   staging          the staging description (ADR-929): the scenarios set pieces compile into
//   contacts         ADR-3238: the rules for what answers a contact, and the switch of their sounds
//   lights           ADR-2422: the authored lights as structure (which exist, of what kind), so a light added, removed,
//                    renamed or duplicated by `document.patch` is one undo entry (the Lights panel records its own)
//   blocks           ADR-2397 (U-14): the project blocks no record above holds -- live, feeds, stems, audio, transport,
//                    render, pathtrace, cameraShotSpans, parkedDirector, autoDirector. `capturedProjectBlocks()` lists them; a test sweeps the engine's
//                    whole block table against it, so a block added to `document.patch {project}` without a record
//                    here fails the build's tests instead of silently not being undoable
//
// Routes live in exactly ONE record: `AutomationChange` (the whole route list, when it moved). The
// effect record this builds never sets `EffectChange::routesTouched` -- that flag belongs to the
// Effects panel's own "+ Add Effect" command -- so a captured command cannot carry two route lists
// that disagree about which is applied last.
//
// The records are the history's own whole-domain ones (`TimelineChange`, `CameraDirectionChange`,
// `AutomationChange`), so an operation measured here is undone by exactly the code a person's edit
// is undone by. There is no second undo.
//
// Cost: one pass over the parameter set and one serialisation of the scene, the sequence and the timeline at
// each end. Measured on the Glowmere multicam project in test_director_undo.cpp; it is an
// operation-boundary cost, never a per-frame one.

#include "params/base_record.hpp"
#include "params/modulation.hpp"
#include "params/timeline.hpp"
#include "scene/camera_rig.hpp"
#include "seq/sequence.hpp"
#include "ui/edit_history.hpp"

#include <nlohmann/json.hpp>

#include <map>
#include <memory>
#include <span>
#include <string_view>
#include <string>
#include <unordered_map>
#include <vector>

namespace avgen::app {

class Engine;

// The project blocks this capture measures itself, by `Engine::projectBlock`'s keys. The other three of the engine's
// table are measured by the records they have always had: the sequence (`timeline`), the effect list (`effects`) and the
// source rack (`automation`, with the sources it carries).
[[nodiscard]] std::span<const std::string_view> capturedProjectBlocks();
// Which record measures a block of `Engine::patchableProjectBlocks()`: "blocks" for the ones this capture reads itself.
[[nodiscard]] std::string_view recordMeasuring(std::string_view block);

class EditCapture {
public:
    // Snapshots every domain. Calling it again restarts the capture.
    // `scene` is the scene written a moment ago, when somebody has it.
    void begin(Engine& engine, std::shared_ptr<const nlohmann::json> scene = nullptr);
    // ADR-2409 (E40): measures only the parameter bases of `paths`, so a slider gesture's begin and commit cost
    // O(paths), not O(document). `finish` then returns a command holding only those parameters' changes.
    void beginValues(Engine& engine, const std::vector<std::string>& paths);
    // The command that takes the engine from the `begin` state to now, already applied (push it;
    // do not replay it). Empty when nothing changed. Closes the capture.
    [[nodiscard]] ui::EditCommand finish(Engine& engine, std::string label);
    // Forgets the capture without building anything.
    void cancel();

    [[nodiscard]] bool open() const { return open_; }

private:
    void finishScene(Engine& engine, ui::EditCommand& command); // ADR-3242

    bool open_ = false;
    bool valuesOnly_ = false; // ADR-2409: `named_` holds the named paths and nothing else was captured
    std::unordered_map<std::string, std::vector<float>> named_; // ADR-2409: what `beginValues` read
    params::BaseRecord bases_;
    seq::Sequence sequence_;
    nlohmann::json sequenceJson_;
    scene::CameraDirection cameras_;    // with bases captured into the rigs: what undo installs
    scene::CameraDirection rawCameras_; // as authored: what decides whether the collection changed
    std::vector<std::string> sequenceTargets_;
    params::Timeline timeline_;
    nlohmann::json timelineJson_;
    std::vector<params::ModRoute> routes_;
    nlohmann::json routesJson_;
    nlohmann::json sources_; // ADR-924: `app::sourcesDocument`
    stage::StagingDesc staging_; // ADR-929: as installed
    nlohmann::json stagingJson_;
    std::map<std::string, std::string> parents_; // node -> parent, "" for a root
    std::vector<directing::Plan> plans_;
    nlohmann::json effectsAuthored_;                 // decides whether the list changed
    std::vector<world::EffectInstance> effects_;     // what undo installs: bases captured
    std::vector<scene::Composition::AuthoredLight> lights_; // ADR-2422: with bases, what undo installs
    nlohmann::json lightsRestJson_;                          // as structure: decides whether the set changed
    contact::RuleSet contacts_;
    nlohmann::json materialTextures_ = nlohmann::json::object(); // every model node's material textures at `begin`
    std::map<std::string, nlohmann::json> blocks_; // ADR-2397: the captured project blocks as `begin` saw them
    std::shared_ptr<const nlohmann::json> scene_; // ADR-3242: the scene file, as `begin` saw it
};

} // namespace avgen::app
