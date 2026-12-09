#include "ui/editor_layout.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <nlohmann/json.hpp>
#include <system_error>

namespace avgen::ui {

using nlohmann::json;

namespace {

constexpr const char* kFormatName = "avgen-editor-layout";
constexpr int kFormatVersion = 1;

// The panels, grouped the way the View menu reads them: what you build with on the left, what you
// inspect and tune on the right, what runs underneath along the bottom. Nothing is assigned to the
// centre -- see DockRegion.
constexpr std::array<EditorPanel, 20> kPanels{{
    {"World Builder", "World Builder", DockRegion::Left, true,
     "recipe, Generate World and the job monitor",
     "Recipe editing and Generate, which replaces the open scene. No Studio surface or tool replaces an open project's scene."},
    // ADR-092. One panel, not two: the brush and the selection are the same job seen from two
    // sides, and an artist who has to remember which of two windows holds "rotate" has been given a
    // filing system rather than a tool. It shows the controls for the mode it is in.
    {"Edit", "Edit", DockRegion::Left, true,
     "place and paint assets, select, move, group and undo",
     "Brush placement, painting and grouping are deep scene work. The Edit workspace's gizmo covers only transform."},
    {"World", "World", DockRegion::Right, true,
     "layers, inspector, scene states, direction, macros and debug draw",
     "States, Direction, Scenarios, Macros and Debug have no replacement. Its Overview and Inspector tabs duplicate Inspect and Edit, and stay by the owner's decision (Q1)."},
    {"Parameters", "Parameters", DockRegion::Right, true, "every exposed parameter, by group",
     "Until Phase E is accepted, it is the one list of every parameter, with the key dot and MIDI Learn. Edit's inspector and search will replace it."},
    {"Composition", "Composition", DockRegion::Right, true,
     "the 2D layers over the frame: text, shapes, timing and keys",
     "The 2D text and shape layers and their keys have no new surface, and writing them waits for the project patch (E1)."},
    {"Sequence", "Sequence", DockRegion::Bottom, true,
     "the piece in time: shots, scene cuts, character cues, lyrics and markers",
     "The full strip: shots, actors, lyrics, clips and treatments. The Timeline in Edit is not a replacement."},
    {"Render", "Render", DockRegion::Right, false, "offline render settings, progress and the queue",
     "A pure path trace is not a job, so only this panel starts one (the owner's decision, Q2). Codec, quality, supersample and AOVs are editable here until the project patch (E1) lands."},
    {"Auto-director", "Auto-director", DockRegion::Right, false,
     "shot mode, timings, lenses and the seed for the camera that cuts to the music",
     "Its settings are the project's autoDirector block. Edit's Camera section replaces it only once the project patch (E1) lands."},
    // ADR-245. Beside the Auto-director, because the Auto-director is now one of the cameras in
    // this list rather than the only camera there is.
    {"Cameras", "Cameras", DockRegion::Right, false,
     "the camera library: what exists, which one is live, and when each is used",
     "The camera library and its shot spans. Edit's Camera section replaces it only once the project patch (E1) lands."},
    // ADR-702 removed the standalone effects panel that sat here. Effects are instances attached to an
    // owner, so their controls are where the owner is edited: the World panel's Inspector (the
    // Environment selection for the World's stack, a node for an entity's, Camera for the camera's)
    // and the Lights panel for a light's. A saved layout that still names the old panel is harmless
    // -- `EditorLayout::slot` returns null for an id the registry does not have.
    //
    // ADR-375. The Environment panel, because the question "why does the sky look like that" was
    // answered until then by scrolling the flat Parameters list.
    //
    // ADR-387 removed the "Tree" panel that used to sit on the next line. It was a scene-specific
    // wrapper: five sections that found their subjects by sniffing parameter names for "leaf",
    // "mote" and "/wind/strength", and a second global wind beside the authoritative one. A saved
    // layout that still names it is harmless -- `EditorLayout::slot` returns null for an id the
    // registry does not have, and the restore skips it.
    {"Environment", "Environment", DockRegion::Right, false,
     "the sky, the fog and the wind field over this world",
     "Edit's Environment section replaces it only after Phase E is accepted and a parity check over every control passes."},
    // The scene's authored local lights. Beside Cameras, because "what is looking at this" and
    // "what is lighting it" are the same kind of question about the same scene. Sky, fog and
    // environment intensity are deliberately NOT here; they are the Environment panel's, which is
    // the boundary the brief's §21 asks for and which that panel already provides.
    {"Lights", "Lights", DockRegion::Right, false,
     "the scene's lights: add, shape, aim and animate them",
     "A light's effect stack is editable here until Edit's Light section gains it (E-14, needs the project patch E1)."},
    {"Control", "Control", DockRegion::Bottom, true, "transport, audio response and performance",
     "Transport, audio response and the performance summary, until Edit's transport strip passes Phase E acceptance."},
    // §13. The data has been machine-readable since ADR-148 and had no surface: the answer to "why
    // is this frame expensive" lived in `--bench-json` and in the log. Closed by its own panel
    // rather than by another section of Control, because the question is asked while looking at a
    // frame that is too slow, and that is not the moment to go hunting inside a transport.
    {"Performance", "Performance", DockRegion::Right, false,
     "where the frame's time goes: GPU passes, CPU phases, what it contains, and the isolation arms",
     "Diagnostics and the isolation arms. Nothing in Studio shows where a frame's time goes."},
    {"Analysis", "Analysis", DockRegion::Bottom, true, "bands, spectrum, onsets and the waveform",
     "The Sonic section and the full spectrum and onset views. Edit shows only meters."},
    // ADR-1025: live Sonic input -- the audio and MIDI pickers, receiving lights, enable, AA, sensitivity and
    // smoothing. Closed by default: an editor that is not being played shows nothing new.
    {"Live", "Live", DockRegion::Right, false,
     "live Sonic input: pick the synth's audio input and the MIDI keyboard, and play",
     "Live input, projection and the performer's controls, until Perform and Show setup pass Phase F acceptance."},
    // ADR-1704: MIDI performance mapping. Along the bottom beside Modulation, because its assignments are a wide table
    // and what they drive is the modulation; closed by default, like Live.
    {"MIDI", "MIDI", DockRegion::Bottom, false,
     "MIDI Learn, the assignments (defaults, scene and project), a live monitor and the devices",
     "MIDI Learn and the assignment tables (defaults, scene and project). Perform shows only a monitor."},
    {"Modulation", "Modulation", DockRegion::Bottom, true,
     "routes, sources, presets, shaders, scene, timeline, control and outputs",
     "Sources, Presets, Shaders and Control have no replacement. Its Routes and Outputs tabs duplicate Edit and stay by the owner's decision (Q1)."},
    {"Graph", "Graph", DockRegion::Bottom, false, "the procedural graph editor",
     "The procedural graph editor has no other surface."},
    {"Help", "Help", DockRegion::Right, false,
     "the documentation: categories, search, shortcuts and contextual topics",
     "The Help menu opens it, and no other help surface exists."},
    // Spec §35, ADR-762: the Director's proposal as a plan -- items marked, changes grouped, and the
    // person's decision. The AI panel keeps the conversation; this is the view of what it proposed.
    {"Director", "Director", DockRegion::Right, false,
     "a proposed plan: what can and cannot be done, what it would change, and Preview / Accept / Reject",
     "Nothing else shows a proposed plan. Create's decision cards answer the engine's own questions (a save or discard, a show hold), not a plan's items, so Preview, Accept, Reject, the preview stills and the UFO set-piece edits live only here (G-6, ADR-2433)."},
    // The Dear ImGui widget gallery used to be listed here. Removed at the owner's request: it is a
    // demo of the UI toolkit rather than a part of this application, it is the one panel in the View
    // menu that does nothing for the work, and a floating window of unrelated widgets turning up in
    // a screenshot of the editor is exactly the confusion it caused.
    //
    // A saved layout that still names it is harmless -- `EditorLayout::slot` returns null for an id
    // the registry does not have, and the restore skips it.
}};

std::size_t regionIndex(DockRegion region) { return static_cast<std::size_t>(region); }

} // namespace

const char* dockRegionName(DockRegion region) {
    switch (region) {
    case DockRegion::Left:
        return "left";
    case DockRegion::Right:
        return "right";
    case DockRegion::Bottom:
        return "bottom";
    case DockRegion::Centre:
        return "centre";
    case DockRegion::Floating:
        return "floating";
    }
    return "floating";
}

CanvasPixel canvasPixelFor(const CanvasRect& canvas, float windowX, float windowY, float scale,
                           std::uint32_t pixelWidth, std::uint32_t pixelHeight) {
    const float localX = canvas.valid() ? canvas.localX(windowX) : windowX;
    const float localY = canvas.valid() ? canvas.localY(windowY) : windowY;
    const float safeScale = std::max(scale, 1e-3f);
    const auto pin = [](float value, std::uint32_t limit) {
        const float top = limit == 0 ? 0.0f : static_cast<float>(limit - 1);
        return static_cast<std::uint32_t>(std::clamp(value, 0.0f, top));
    };
    return {pin(localX * safeScale, pixelWidth), pin(localY * safeScale, pixelHeight)};
}

std::span<const EditorPanel> editorPanels() { return {kPanels.data(), kPanels.size()}; }

const EditorPanel* findEditorPanel(std::string_view id) {
    const auto it = std::ranges::find(kPanels, id, &EditorPanel::id);
    return it == kPanels.end() ? nullptr : &*it;
}

LayoutRatios defaultLayoutRatios() { return {}; }

float splitRatioWithin(float fractionOfWhole, float remainingFractionOfWhole) {
    if (remainingFractionOfWhole <= 0.0f) {
        return 0.0f;
    }
    return std::clamp(fractionOfWhole / remainingFractionOfWhole, 0.0f, 0.9f);
}

EditorLayout::EditorLayout() {
    flags_.reserve(kPanels.size());
    for (const EditorPanel& panel : kPanels) {
        flags_.push_back({panel.id, panel.openByDefault});
    }
}

void EditorLayout::restoreDefaults() {
    for (Flag& flag : flags_) {
        const EditorPanel* panel = findEditorPanel(flag.id);
        flag.on = panel != nullptr && panel->openByDefault;
    }
    for (std::uint32_t& node : regionNodes_) {
        node = 0;
    }
}

const EditorLayout::Flag* EditorLayout::find(std::string_view id) const {
    const auto it = std::ranges::find(flags_, id, &Flag::id);
    return it == flags_.end() ? nullptr : &*it;
}

EditorLayout::Flag* EditorLayout::find(std::string_view id) {
    const auto it = std::ranges::find(flags_, id, &Flag::id);
    return it == flags_.end() ? nullptr : &*it;
}

bool EditorLayout::visible(std::string_view id) const {
    const Flag* flag = find(id);
    return flag != nullptr && flag->on;
}

void EditorLayout::setVisible(std::string_view id, bool on) {
    if (Flag* flag = find(id); flag != nullptr) {
        flag->on = on;
    }
}

bool* EditorLayout::slot(std::string_view id) {
    Flag* flag = find(id);
    return flag == nullptr ? nullptr : &flag->on;
}

std::uint32_t EditorLayout::regionNode(DockRegion region) const { return regionNodes_[regionIndex(region)]; }

void EditorLayout::setRegionNode(DockRegion region, std::uint32_t node) {
    regionNodes_[regionIndex(region)] = node;
}

std::uint64_t EditorLayout::signature() const {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    const auto mix = [&hash](std::uint64_t value) {
        hash ^= value;
        hash *= 0x100000001b3ull;
    };
    for (const Flag& flag : flags_) {
        mix(flag.on ? 1u : 0u);
    }
    for (const std::uint32_t node : regionNodes_) {
        mix(node);
    }
    return hash;
}

Result<void> EditorLayout::load(const std::filesystem::path& file) {
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) {
        return {};
    }
    std::ifstream in(file);
    if (!in) {
        return fail("cannot open '{}' for reading", file.string());
    }
    const json doc = json::parse(in, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        return fail("'{}' is not a valid editor layout", file.string());
    }
    const auto format = doc.find("format");
    if (format == doc.end() || !format->is_string() || format->get<std::string>() != kFormatName) {
        return fail("'{}' is not an editor layout: expected format '{}'", file.string(), kFormatName);
    }
    const auto version = doc.find("version");
    if (version == doc.end() || !version->is_number_integer()) {
        return fail("'{}' is missing an integer 'version'", file.string());
    }
    if (version->get<int>() > kFormatVersion || version->get<int>() < 1) {
        return fail("'{}' has unsupported editor layout version {}", file.string(), version->get<int>());
    }

    // Parsed into locals first: a file that fails halfway through must not leave half of the
    // previous layout replaced, which is the state nobody can describe in a bug report.
    std::vector<Flag> flags = flags_;
    std::uint32_t nodes[5] = {0, 0, 0, 0, 0};
    if (const auto panels = doc.find("panels"); panels != doc.end()) {
        if (!panels->is_object()) {
            return fail("'{}': 'panels' must be an object", file.string());
        }
        for (const auto& [id, value] : panels->items()) {
            if (!value.is_boolean()) {
                return fail("'{}': panel '{}' must be true or false", file.string(), id);
            }
            const auto it = std::ranges::find(flags, id, &Flag::id);
            if (it != flags.end()) {
                it->on = value.get<bool>();
            }
        }
    }
    if (const auto regions = doc.find("regions"); regions != doc.end()) {
        if (!regions->is_object()) {
            return fail("'{}': 'regions' must be an object", file.string());
        }
        for (const DockRegion region : {DockRegion::Left, DockRegion::Right, DockRegion::Bottom,
                                        DockRegion::Centre}) {
            const auto node = regions->find(dockRegionName(region));
            if (node != regions->end() && node->is_number_unsigned()) {
                nodes[regionIndex(region)] = node->get<std::uint32_t>();
            }
        }
    }
    // Copied in element by element rather than assigned over: slot() hands out pointers into
    // flags_, and replacing the vector would move the buffer out from under any that are live.
    for (std::size_t i = 0; i < flags_.size(); ++i) {
        flags_[i].on = flags[i].on;
    }
    std::ranges::copy(nodes, std::begin(regionNodes_));
    return {};
}

Result<void> EditorLayout::save(const std::filesystem::path& file) const {
    std::error_code ec;
    if (const std::filesystem::path parent = file.parent_path(); !parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }
    json doc;
    doc["format"] = kFormatName;
    doc["version"] = kFormatVersion;
    json panels = json::object();
    for (const Flag& flag : flags_) {
        panels[std::string(flag.id)] = flag.on;
    }
    doc["panels"] = std::move(panels);
    json regions = json::object();
    for (const DockRegion region : {DockRegion::Left, DockRegion::Right, DockRegion::Bottom,
                                    DockRegion::Centre}) {
        regions[dockRegionName(region)] = regionNodes_[regionIndex(region)];
    }
    doc["regions"] = std::move(regions);

    std::ofstream out(file);
    if (!out) {
        return fail("cannot open '{}' for writing", file.string());
    }
    out << doc.dump(2) << '\n';
    if (!out) {
        return fail("failed to write '{}'", file.string());
    }
    return {};
}


std::size_t EditorLayout::ensureRegionsOccupied() {
    std::size_t reopened = 0;
    for (const DockRegion region : {DockRegion::Left, DockRegion::Right, DockRegion::Bottom}) {
        const EditorPanel* first = nullptr;
        bool occupied = false;
        for (const EditorPanel& panel : editorPanels()) {
            if (panel.region != region) {
                continue;
            }
            if (first == nullptr) {
                first = &panel;
            }
            if (visible(panel.id)) {
                occupied = true;
                break;
            }
        }
        if (!occupied && first != nullptr) {
            setVisible(first->id, true);
            ++reopened;
        }
    }
    return reopened;
}

} // namespace avgen::ui
