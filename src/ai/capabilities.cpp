#include "ai/capabilities.hpp"

#include "api/describe.hpp"
#include "api/renderers.hpp"
#include "api/version.hpp"
#include "app/engine.hpp"
#include "scene/composition.hpp"

#include <algorithm>

namespace avgen::ai {
namespace {

// Authored, and mostly about honesty. Every `available = false` entry names the reason and the
// smallest thing that would change it, because "unsupported" without a reason is indistinguishable
// from "forgotten" and an agent cannot reason about either.
const std::vector<DomainCapability> kDomains = {
    {"parameter", "Parameters",
     "The engine's universal value surface: every scene, camera, environment, material, light-rig "
     "and post value with a path, type, range and metadata. Readable, writable, keyframeable and "
     "modulatable.",
     true, {}},
    {"scene", "Scene and nodes",
     "Composition nodes: find them, read them, move them, show and hide them. Transforms are "
     "parameters, so they animate and save like everything else.",
     true, {}},
    {"camera", "Camera",
     "Pose, mode, field of view, framing a subject, and the physical lens, exposure and focus "
     "settings.",
     true, {}},
    {"environment", "Environment and atmosphere",
     "Sky, sun, fog, volumetrics, wind, ambient brightness and exposure.", true, {}},
    {"material", "Materials",
     "Per-node emissive boost and roughness, and per-part tint, emissive colour, emissive gain, "
     "roughness and opacity on procedural nodes. Emissive values are HDR and are not clamped.",
     true, {}},
    {"lighting", "Lighting",
     "Reading every light in the flattened scene, and the light-rig parameters that drive them.",
     true, {}},
    {"sequencer", "Timeline and automation",
     "Keyframing any parameter against seconds or beats, reading tempo and playhead, removing "
     "tracks, seeking.",
     true, {}},
    {"audio", "Audio analysis",
     "Loudness, frequency bands, spectral centroid, onsets, tempo, beat position and musical event "
     "history.",
     true, {}},
    {"signal", "Signals", "Every named control signal on the bus and its live value.", true, {}},
    {"modulation", "Modulation",
     "Connecting a signal to a parameter with depth, operation, polarity, smoothing and envelopes.",
     true, {}},
    {"performance", "Performance",
     "Frame time, GPU time, draw calls, triangles, culling, light count and per-pass GPU cost.",
     true, {}},
    {"project", "Project and rollback",
     "Project state, and snapshots of the parameter domain used as the transaction primitive.",
     true, {}},
    // ADR-2153: the Session's own tools.
    {"session", "The session",
     "Who this session is and what it may do: the client, its permissions, the versions, the project's state, "
     "the open transaction, and per tool whether it is supported, available in this host and permitted.",
     true, {}},
    {"transaction", "Transactions",
     "Explicit transactions: begin, commit (one undo in Studio), roll back (the project document and the files "
     "its calls created), status. Irreversible calls inside one are refused unless accepted.",
     true, {}},
    // ADR-2154.
    {"transport", "Time policy",
     "What the world clock does while nothing is playing (running, stopped-frozen, stopped-ambient, stepped, "
     "offline), which policies this host offers, and stepping time by playing at a fixed rate.",
     true, {}},

    // ---- what this build deliberately does not expose -------------------------------------------
    // ADR-2152 (C3): the old text said node creation and deletion were not exposed because a rollback
    // could not undo them. The scene domain has both now, and the rollback snapshot captures the
    // composition (ai::SnapshotStore::captureDocument), so what is left unexposed is the entities'.
    {"entity", "Entities and their behaviour",
     "Reading what each entity drives, its behaviours and reactions, and its profile.", true,
     "Adding, removing or re-profiling an entity is not exposed; scene nodes are created, deleted "
     "and parented in the scene domain."},
    {"terrain", "Terrain", {}, false,
     "Not exposed. The LOD and view-distance knobs on an existing terrain node are parameters, reachable through the "
     "parameter domain."},
    // ADR-3171: water bodies are placed with scene.create_water and changed with scene.set_water (scene domain).
    {"water", "Water",
     "Water bodies made with scene.create_water and changed with scene.set_water: still ponds and lakes from an outline "
     "or an ellipse and a level, and streams and rivers from a centreline, which flow downstream at a speed you give, "
     "faster on steeper and narrower reaches: ripples, a soft shoreline, depth colour and reflections of the scene "
     "around it.",
     true,
     "Not exposed: routing a body's settings to a signal. Whatever water "
     "parameters a terrain's own water registers can be found and set through the parameter domain."},
    // ADR-3186: shader layers an agent writes (shader.check, shader.add, shader.set, shader.remove, shader.list).
    {"shader", "Custom shader layers",
     "Full-frame WGSL shader layers written for a look the engine's settings cannot make: over the scene before tone "
     "mapping (post), after the trails (late) or behind it (background), with time, audio bands, onsets, beat and bar "
     "phase, the audio spectrum and waveform, the scene image, the scene's depth (post and late) and feedback targets to read. A layer is checked on the GPU (compiled, "
     "timed, previewed) before it joins; its inputs are parameters, so routes and keys drive them. A shader can also draw a "
     "model's surface (stage surface): colour, roughness, metalness, emission, opacity and fine relief, lit by the engine.",
     true,
     "Not exposed: a surface shader on an animated character, a scatter or a primitive, one that "
     "moves the outline, and compute shaders. A loop must "
     "have a fixed bound; a layer over the frame-time budget is refused."},
    // ADR-3391: look_picker.set, list, remove, save_favourite and control.
    {"look_picker", "Looks that change by themselves",
     "Pickers that choose among shader layers, a parameter's values and ranges of numbers, crossfade, and do not repeat a "
     "recent look while there is an unused one: on a signal, a timer, bars, the timeline or by hand, with hold, locks and "
     "favourites.",
     true,
     "Not exposed: choosing among scene nodes or whole scenes."},
    // ADR-3398
    {"harmony", "Colours that follow the chord",
     "Wheels of twelve colours, one for each note, and what in the scene the root, third and fifth of the chord being "
     "played colour. The notes are the person's keyboard or the project's MIDI file.",
     true,
     "Not exposed: chords found in sound."},
    // ADR-3393: overlay.text, overlay.shape, overlay.picture, overlay.list, overlay.remove.
    {"overlay", "Words, shapes and logos over the picture",
     "Words, simple shapes and picture files (PNG with transparency) over the finished picture, live and in renders: an "
     "artist's name, a title, a frame, a logo. Every value is a parameter that a route, a key or a look picker can move.",
     true,
     "Not exposed: words that belong to an overlay of the sequence."},
    // ADR-3320: the live tools' mappings and channels (project.set_live_mode is in the project domain).
    {"midi", "MIDI mappings and control channels",
     "Mapping controllers, notes, the pitch wheel and pressure to parameters, macro knobs and named control channels, "
     "and declaring those channels. A project is made live (following live audio and MIDI) with "
     "project.set_live_mode.",
     true,
     "Not exposed: opening or choosing audio and MIDI devices, OSC settings, app actions and the person's controller "
     "rig."},
    {"nav", "Where a crowd can walk",
     "The surface a crowd walks on, its walls and doorways, and the route between two points.", true, {}},
    {"crowd", "Crowds", "Groups of walkers: who is in them, how they move, and when and where they go.", true, {}},
    {"contact", "What touches what",
     "Footsteps, brushes and landings: when, where and on what, why one did or did not happen, and what the scene does "
     "about them.",
     true, {}},
    {"director", "Direction", "Planning a piece: subjects and what they can do, reactivity, shots, events, and comparing results.", true, {}},
    {"sequence", "Shots and sections", "The piece's shots, section and cue markers, and text over the picture.", true, {}},
    {"timeline", "Track groups", "Finding the timeline's tracks and grouping, naming, colouring and folding them.", true, {}},
    {"field", "Influence fields", "Places in the scene that change how strongly what is in them reacts to the music.", true, {}},
    {"world", "Generated worlds", "Filling a terrain with plants and rocks from a named recipe.", true, {}},
    {"asset", "Assets", "Finding, inspecting, previewing and importing models, textures and audio.", true, {}},
    {"reference", "References from the web", "Downloading pictures, models and texture sets into the project to work from.", true, {}},
    {"document", "The whole document", "Reading, checking and patching the scene file itself, for what no other tool sets.", true, {}},
    {"view", "The viewport", "Whether the viewport draws the full picture or a fast draft.", true, {}},
    {"job", "Jobs", "Following, waiting for and stopping renders and other long work.", true, {}},
    {"output", "Finished renders", "Finding what earlier renders wrote.", true, {}},
    // Studio has these when the person has connected the app. Elsewhere they have no tools and the last line says why.
    {"blender", "Blender", "Looking into Blender files and Blender's manual, and changing a model there.", false,
     "Only in Studio, and only with Blender connected in its settings."},
    {"houdini", "Houdini", "Effects, simulations and models made with Houdini.", false,
     "Only in Studio, and only with Houdini connected in its settings."},
    {"designer", "Substance Designer", "Making and editing Substance materials, and baking a model's maps.", false,
     "Only in Studio, and only with Substance Designer connected in its settings."},
    {"painter", "Substance Painter", "Texturing a model with Painter's smart materials.", false,
     "Only in Studio, and only with Substance Painter connected in its settings."},
    {"sampler", "Substance Sampler", "Turning a photo into a material.", false,
     "Only in Studio, and only with Substance Sampler connected in its settings."},
    {"character", "Characters", "Getting to know a character: its skeleton, its parts and what it can do.", false,
     "Only in Studio: it reads the project's own files."},
    {"motion", "Motions", "Adding a motion to the project for its characters.", false,
     "Only in Studio: it writes to the project's own files."},
    {"footage", "Filmed takes", "Looking through a video of a person acting and reading their movement from it for a character.", true, {}},
    {"picture", "Pictures", "Enlarging a part of a picture in the project, to look closely at it.", true, {}},
    {"capability", "What AV Gen can do", "This list, and every tool by name.", true, {}},
    // ADR-2152 (C3): the old text said per-light editing needed each light to register parameters.
    // Authored scene lights already do (Composition registers lights/<id>/*).
    {"light-editing", "Adding and removing lights", {}, false,
     "Not exposed yet: it changes the scene document. A light the scene file authors has parameters (lights/<id>/enabled, "
     "intensity, color, position, temperature, tint, castsShadow, range and more). Lights a rig drives are changed "
     "through lightrig/*; lights the ecology derives are rebuilt every frame and are not editable."},
    {"render", "Rendering",
     "Measuring what the camera sees, capturing one frame, and rendering a range to files as a job.", true, {}},
    {"rehearsal", "Rehearsing a live scene",
     "Playing made-up notes into a private copy of a live project and saying what each one did.", true, {}},
    {"vision", "Looking at the picture",
     "render.capture writes one frame to a PNG in the project folder and gives its path: read that file to see it. "
     "For motion render a clip (render.start, output video) and look at its frames with footage.look. A clip loses about a "
     "tenth of the finest shimmer: judge flicker smaller than a pixel on a few PNG frames.",
     true,
     "Nothing here plays a video or watches the piece run, so judge motion from frames in order and say that is how it was "
     "judged. The person's screen cannot be seen: only pictures they share, and frames rendered here. A client outside "
     "Studio is given the path only, and must be able to open files itself."},
};

} // namespace

const std::vector<DomainCapability>& domainCapabilities() { return kDomains; }

nlohmann::json capabilityDocument(const ToolRegistry& registry, const app::Engine& engine) {
    auto& mutableEngine = const_cast<app::Engine&>(engine); // NOLINT: the accessors are non-const

    // Availability is GENERATED, not declared (Director program 0.5). A domain is available when
    // the registry has tools in it: the authored `available` flag went stale the moment a tool
    // landed in a domain it called unavailable -- `entity` and `render` both said "not exposed"
    // while listing `entity.list` and `render.probe`. The authored reason survives as `limits`,
    // because what a domain still cannot do is worth saying; it just no longer decides anything.
    const auto operationsIn = [&](std::string_view id) {
        nlohmann::json operations = nlohmann::json::array();
        for (const Tool* tool : registry.all()) {
            if (tool->definition.domain() != id) {
                continue;
            }
            nlohmann::json op;
            op["name"] = tool->definition.name;
            op["description"] = tool->definition.description;
            op["readOnly"] = tool->definition.annotations.readOnly;
            op["mutatesProject"] = tool->definition.annotations.mutatesProject;
            op["mutatesSession"] = tool->definition.annotations.mutatesSession;
            op["destructive"] = tool->definition.annotations.destructive;
            op["idempotent"] = tool->definition.annotations.idempotent;
            op["expensive"] = tool->definition.annotations.expensive;
            op["reversible"] = tool->definition.annotations.undoable;
            op["requiresMainThread"] = tool->definition.annotations.requiresMainThread;
            operations.push_back(std::move(op));
        }
        return operations;
    };
    nlohmann::json domains = nlohmann::json::array();
    std::vector<std::string> described;
    for (const DomainCapability& domain : kDomains) {
        described.push_back(domain.id);
        nlohmann::json j;
        j["id"] = domain.id;
        j["title"] = domain.title;
        if (!domain.description.empty()) {
            j["description"] = domain.description;
        }
        nlohmann::json operations = operationsIn(domain.id);
        // ADR-2150: "supported" means THIS BUILD can do it (it has tools in the domain). Whether it can be done
        // in this session (available: the host hook, the GPU, the audio) and whether this client may (permitted)
        // are separate answers, given per tool by the session (session.info), never inferred from this one.
        const bool supported = !operations.empty() || domain.available;
        j["supported"] = supported;
        if (!domain.unavailableReason.empty()) {
            j[supported ? "limits" : "unsupportedReason"] = domain.unavailableReason;
        }
        if (!operations.empty()) {
            j["operations"] = std::move(operations);
        }
        domains.push_back(std::move(j));
    }
    // A domain a tool names that nobody wrote prose for is still a domain: listed, not dropped.
    for (const Tool* tool : registry.all()) {
        const std::string id(tool->definition.domain());
        if (std::find(described.begin(), described.end(), id) != described.end()) {
            continue;
        }
        described.push_back(id);
        domains.push_back({{"id", id}, {"title", id}, {"supported", true}, {"operations", operationsIn(id)}});
    }

    nlohmann::json present;
    present["composition"] = mutableEngine.composition() != nullptr;
    present["nodes"] =
        mutableEngine.composition() != nullptr ? mutableEngine.composition()->nodes().size() : 0;
    present["audio"] = engine.hasAudio();
    present["analysis"] = engine.hasFrame();
    present["lights"] = engine.scene().lights.size();
    present["timelineTracks"] = mutableEngine.timeline().tracks().size();
    present["modulationRoutes"] = mutableEngine.modulator().routes().size();
    present["lightRig"] = std::any_of(mutableEngine.params().ordered().begin(),
                                      mutableEngine.params().ordered().end(),
                                      [](const params::IParameter* p) {
                                          return p->group() == "lightrig";
                                      });
    present["sky"] = mutableEngine.params().find("env/sky/enabled") != nullptr;
    present["fog"] = mutableEngine.params().find("scene/volumeDensity") != nullptr; // ADR-705: the one density

    nlohmann::json out;
    out["engine"] = "AV Gen";
    out["version"] = api::version().toJson(); // ADR-2150: the same identity as avgen --version
    // ADR-2152: what this build can parse, generated (api::featureList). Supported, not available: a
    // feature here is one the parser reads, which says nothing about this session's GPU, audio or files.
    out["features"] = api::featureList();
    // ADR-2341: the renderers this build has (render.renderers has their settings schemas).
    out["renderers"] = api::rendererList();
    out["domains"] = std::move(domains);
    out["thisSession"] = std::move(present);
    out["transaction"] =
        "AI changes run inside one transaction per task. A task that fails or is cancelled is rolled "
        "back to a snapshot of the project taken before its first change. A task that succeeds is "
        "ONE entry on the editor's undo history, covering parameter values, the sequence, the "
        "camera collection and camera track, timeline keys, modulation routes and added nodes, so "
        "the user undoes it with the same Cmd+Z as their own edits. A node a task deletes cannot "
        "be brought back by that undo.";
    return out;
}

nlohmann::json capabilityAnswer(const ToolRegistry& registry, const app::Engine& engine, const std::string& domain) {
    nlohmann::json doc = capabilityDocument(registry, engine);
    if (!domain.empty()) {
        for (const nlohmann::json& d : doc.at("domains")) {
            if (d.at("id") == domain) {
                return nlohmann::json{{"domain", d}};
            }
        }
        return nullptr;
    }
    for (nlohmann::json& d : doc.at("domains")) {
        if (!d.contains("operations")) {
            continue;
        }
        // Names only: with every operation an object of its own, the list outgrew one reply.
        for (const nlohmann::json& op : d.at("operations")) {
            d[op.at("readOnly").get<bool>() ? "reads" : "edits"].push_back(op.at("name"));
        }
        d.erase("operations");
    }
    return doc;
}

nlohmann::json capabilityPage(nlohmann::json document, std::size_t offset, std::size_t budget) {
    const nlohmann::json domains = std::move(document.at("domains"));
    nlohmann::json page = offset == 0 ? std::move(document) : nlohmann::json::object();
    page["domains"] = nlohmann::json::array();
    page["offset"] = offset;
    page["nextOffset"] = nullptr;
    std::size_t later = 0; // what naming the domains still to come takes
    for (std::size_t i = offset; i < domains.size(); ++i) {
        later += domains[i].at("id").dump().size() + 1;
    }
    std::size_t used = page.dump().size() + std::string_view(R"(,"moreDomains":[])").size() + 8;
    std::size_t i = offset;
    for (; i < domains.size(); ++i) {
        const std::size_t size = domains[i].dump().size() + 1;
        const std::size_t rest = later - (domains[i].at("id").dump().size() + 1);
        if (i > offset && used + size + rest > budget) {
            break;
        }
        used += size;
        later = rest;
        page["domains"].push_back(domains[i]);
    }
    if (i < domains.size()) {
        page["nextOffset"] = i;
        page["moreDomains"] = nlohmann::json::array();
        for (; i < domains.size(); ++i) {
            page["moreDomains"].push_back(domains[i].at("id"));
        }
    }
    return page;
}

} // namespace avgen::ai
