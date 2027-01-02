#include "ui/world_edit_panel.hpp"

#include "ui/style.hpp"
#include "ui/world_context_menu.hpp"
#include "ui/kit/controls.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/theme.hpp"

#include "core/log.hpp"

#include "scene/composition.hpp"

#include <fmt/format.h>
#include <imgui.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace avgen::ui {
namespace {

// A swatch standing in for a thumbnail (§19: "an artist palette, not a filename list"). A rendered
// thumbnail per asset would be the real answer and needs an offscreen pass this editor does not own
// this pass; a shape and a colour derived from the asset's own category, height and emission is not
// a picture of the asset, but it does sort the palette visually and it does not pretend to be more
// than it is.
ImU32 swatchColour(const assets::AssetDescriptor& asset) {
    switch (asset.category) {
    case assets::AssetCategory::Flora:
        return IM_COL32(96, 170, 108, 255);
    case assets::AssetCategory::Fungi:
        return IM_COL32(178, 126, 196, 255);
    case assets::AssetCategory::Rock:
        return IM_COL32(140, 140, 146, 255);
    case assets::AssetCategory::Crystal:
        return IM_COL32(110, 196, 220, 255);
    case assets::AssetCategory::Creature:
        return IM_COL32(224, 158, 96, 255);
    case assets::AssetCategory::Structure:
    case assets::AssetCategory::Architectural:
        return IM_COL32(176, 152, 112, 255);
    case assets::AssetCategory::Water:
        return IM_COL32(84, 132, 200, 255);
    default:
        return IM_COL32(150, 154, 160, 255);
    }
}

// The swatch: a bar whose height is the asset's real height against the tallest in view, so a
// palette shows scale at a glance. That is the number a placement gets wrong most often.
void drawSwatch(const assets::AssetDescriptor& asset, float tallest, float side) {
    ImDrawList* list = ImGui::GetWindowDrawList();
    const ImVec2 lo = ImGui::GetCursorScreenPos();
    const ImVec2 hi(lo.x + side, lo.y + side);
    list->AddRectFilled(lo, hi, ImGui::GetColorU32(palette().control), 3.0f);
    const float fraction =
        tallest > 0.01f ? std::clamp(asset.effectiveHeight() / tallest, 0.06f, 1.0f) : 0.5f;
    const float barTop = hi.y - (side - 6.0f) * fraction - 3.0f;
    list->AddRectFilled(ImVec2(lo.x + side * 0.32f, barTop), ImVec2(hi.x - side * 0.32f, hi.y - 3.0f),
                        swatchColour(asset), 1.5f);
    if (asset.material.emissive > 0.01f) {
        // A ring for anything that glows, because in this world that is the single most important
        // fact about a species and it is invisible in a name.
        list->AddCircle(ImVec2((lo.x + hi.x) * 0.5f, lo.y + side * 0.22f), side * 0.12f,
                        ImGui::GetColorU32(palette().warning), 0, 1.6f);
    }
    list->AddRect(lo, hi, ImGui::GetColorU32(palette().line), 3.0f);
    ImGui::Dummy(ImVec2(side, side));
}

std::string named(std::string_view word) {
    std::string out(word);
    if (!out.empty() && out[0] >= 'a' && out[0] <= 'z') {
        out[0] = static_cast<char>(out[0] - 'a' + 'A');
    }
    return out;
}

session::Gate off(std::string why) { return session::Gate{session::GateState::Disabled, std::move(why), {}}; }

void tip(const char* text) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_AllowWhenDisabled)) {
        tooltipUnformatted(text);
    }
}

} // namespace

void WorldEditPanel::draw(app::Engine& engine, WorldEditor& editor, const assets::AssetLibrary* library) {
    // The mode is the thing that changes what every click does, so it is always in the same place, as wide as the panel.
    static constexpr kit::Segment kModes[] = {{.label = "Select", .tooltip = "Click things, move them, put them in groups (Q)"},
                                              {.label = "Place", .tooltip = "Paint things into the world (B)"}};
    ImGui::SetNextItemWidth(-1.0f);
    if (const int pressed = kit::segmented("mode", kModes, 2, editor.mode == EditorMode::Place ? 1 : 0, 2); pressed >= 0) {
        editor.mode = pressed == 1 ? EditorMode::Place : EditorMode::Select;
    }
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    if (editor.mode == EditorMode::Place) {
        drawPalette(editor, library);
        drawBrush(editor);
    } else {
        drawModeBar(engine, editor);
        drawSelection(engine, editor);
    }
    drawObjects(engine, editor);
    drawHistory(engine, editor);
}

void WorldEditPanel::drawModeBar(app::Engine& engine, WorldEditor& editor) {
    static_cast<void>(engine);
    if (kit::beginCard({.id = "Move and turn", .title = "Move and turn"})) {
        static constexpr kit::Segment kTools[] = {{.label = "Move", .tooltip = "2"}, {.label = "Rotate", .tooltip = "3"}, {.label = "Scale", .tooltip = "4"}};
        (void)kit::fieldRow("Tool");
        if (const int pressed = kit::segmented("tool", kTools, 3, static_cast<int>(editor.gizmoMode), 3); pressed >= 0) {
            editor.gizmoMode = static_cast<GizmoMode>(pressed);
        }
        (void)kit::fieldRow("Axes");
        kit::check("The object's own", &editor.localSpace);
        kit::rowTip("Moves it along its own sides, not the world's (X)");
        (void)kit::fieldRow("Snap to");
        const float each = std::floor((ImGui::CalcItemWidth() - 12.0f) / 3.0f);
        kit::number("##grid", &editor.snap.move, 0.0f, 50.0f, "%.2f m", each, 0.05f);
        tip("A move lands on a multiple of it. 0 is off.");
        ImGui::SameLine(0.0f, 6.0f);
        kit::number("##angle", &editor.snap.rotate, 0.0f, 90.0f, "%.0f deg", each, 1.0f);
        tip("A turn lands on a multiple of it. 0 is off.");
        ImGui::SameLine(0.0f, 6.0f);
        kit::number("##step", &editor.snap.scale, 0.0f, 1.0f, "%.2fx", each, 0.01f);
        tip("A size lands on a multiple of it. 0 is off.");
    }
    kit::endCard();
}

void WorldEditPanel::drawPalette(WorldEditor& editor, const assets::AssetLibrary* library) {
    const bool none = library == nullptr || library->size() == 0;
    const kit::Heading state = !editor.brushAssetId.empty() ? kit::Heading{.text = editor.brushAssetId, .dot = 1} : kit::Heading{.text = "Nothing chosen"};
    if (!kit::beginCard({.id = "Paint with", .title = "Paint with", .state = state})) {
        kit::endCard();
        return;
    }
    if (none) {
        kit::cardNote(kit::Tone::Warning, "No asset library was found, so there is nothing to paint with.");
        kit::endCard();
        return;
    }

    kit::searchBox("##filter", "Find something", filter_, sizeof(filter_));
    const std::string filter = filter_;

    // Buttons rather than a list that opens: the kinds are the way an artist thinks about this library.
    const std::vector<assets::AssetCategory> categories = assets::allAssetCategories();
    const float left = ImGui::GetCursorPosX();
    const float edge = ImGui::GetContentRegionAvail().x + left;
    for (std::size_t i = 0; i <= categories.size(); ++i) {
        const int id = static_cast<int>(i);
        const bool on = categoryFilter_ == id;
        const std::string label = i == 0 ? std::string("All") : named(assets::assetCategoryName(categories[i - 1]));
        if (i > 0) {
            ImGui::SameLine(0.0f, 4.0f);
            if (ImGui::GetCursorPosX() + kit::buttonSize(label.c_str()).x > edge) {
                ImGui::NewLine();
            }
        }
        if (kit::button(label.c_str(), {.on = on})) {
            categoryFilter_ = on ? 0 : id;
        }
    }

    // The tallest thing in view, so the swatch bars mean something relative to each other.
    float tallest = 0.01f;
    for (const auto& asset : library->assets()) {
        tallest = std::max(tallest, asset.effectiveHeight());
    }

    const float side = 46.0f;
    ImGui::BeginChild("##palette", ImVec2(0.0f, 210.0f));
    ImGui::PushTextWrapPos(0.0f); // not a guard: it has to end before the list's own window does
    const float available = ImGui::GetContentRegionAvail().x;
    const auto perRow = std::max(1, static_cast<int>(available / (side + ImGui::GetStyle().ItemSpacing.x)));
    int column = 0;
    for (const auto& asset : library->assets()) {
        if (categoryFilter_ != 0 &&
            asset.category != categories[static_cast<std::size_t>(categoryFilter_ - 1)]) {
            continue;
        }
        if (!filter.empty() && asset.id.find(filter) == std::string::npos &&
            asset.name.find(filter) == std::string::npos) {
            continue;
        }
        ImGui::PushID(asset.id.c_str());
        const bool armed = asset.id == editor.brushAssetId;
        const ImVec2 start = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("##pick", ImVec2(side, side))) {
            editor.brushAssetId = armed ? std::string() : asset.id;
            editor.mode = EditorMode::Place;
        }
        const bool hovered = ImGui::IsItemHovered();
        ImGui::SetCursorScreenPos(start);
        drawSwatch(asset, tallest, side);
        if (armed || hovered) {
            ImGui::GetWindowDrawList()->AddRect(start, ImVec2(start.x + side, start.y + side),
                                                ImGui::GetColorU32(armed ? palette().accent : palette().textMuted),
                                                3.0f, 0, armed ? 2.5f : 1.5f);
        }
        if (hovered) {
            ImGui::BeginTooltip();
            ImGui::TextUnformatted(asset.name.empty() ? asset.id.c_str() : asset.name.c_str());
            kit::muted(fmt::format("{}, {:.1f} m tall, {:.1f} by {:.1f} m", named(assets::assetCategoryName(asset.category)), asset.effectiveHeight(), asset.naturalSize.x,
                                   asset.naturalSize.z));
            if (asset.triangles > 0) {
                kit::muted(fmt::format("{} triangles", asset.triangles));
            }
            kit::muted(fmt::format("Importance {:.2f}", asset.visualImportance));
            if (asset.material.emissive > 0.01f) {
                kit::muted(fmt::format("Glows, {:.2f}", asset.material.emissive));
            }
            ImGui::EndTooltip();
        }
        ImGui::PopID();
        if (++column % perRow != 0) {
            ImGui::SameLine();
        }
    }
    ImGui::PopTextWrapPos();
    ImGui::EndChild();

    if (kit::button("Put it down", {.tooltip = "Paint with nothing"}, editor.brushAssetId.empty() ? off("Nothing is chosen.") : session::Gate::ok())) {
        editor.brushAssetId.clear();
    }
    kit::endCard();
}

void WorldEditPanel::drawBrush(WorldEditor& editor) {
    app::PlacementSettings& brush = editor.brush;
    static const char* const kModes[] = {"One", "Scatter", "Cluster", "Landmark", "Eraser", "Replace"};
    int mode = std::clamp(static_cast<int>(brush.mode), 0, 5);
    if (kit::beginCard({.id = "Brush", .title = "Brush", .state = {.text = kModes[mode]}})) {
        (void)kit::fieldRow("Does");
        if (kit::combo("##mode", &mode, kModes, 6)) {
            brush.mode = static_cast<app::PlacementMode>(mode);
        }
        switch (brush.mode) {
        case app::PlacementMode::Brush:
        case app::PlacementMode::Replace:
            kit::sliderRow("Radius", &brush.brushRadius, 0.5f, 60.0f, "%.1f m");
            kit::sliderRow("Spacing", &brush.spacing, 0.1f, 12.0f, "%.2f m", "The closest two of them may ever be");
            kit::sliderRow("Density", &brush.density, 0.05f, 1.0f, "%.2f", "How much of the room between them is used");
            break;
        case app::PlacementMode::Cluster: {
            float count = static_cast<float>(brush.clusterCount);
            if (kit::sliderRow("Count", &count, 1.0f, 60.0f, "%.0f")) {
                brush.clusterCount = static_cast<int>(std::lround(count));
            }
            kit::sliderRow("Spread", &brush.clusterRadius, 0.1f, 20.0f, "%.2f m");
            kit::sliderRow("Clumping", &brush.clustering, 0.0f, 1.0f, "%.2f", "0 is even; 1 is heaped in the middle");
            break;
        }
        case app::PlacementMode::Landmark:
            kit::sliderRow("Size", &brush.landmarkScale, 1.0f, 30.0f, "%.1fx", "Times its own size");
            break;
        case app::PlacementMode::Eraser:
            kit::sliderRow("Radius", &brush.brushRadius, 0.5f, 60.0f, "%.1f m");
            break;
        case app::PlacementMode::Single:
            break;
        }
        if (brush.mode != app::PlacementMode::Eraser) {
            if (kit::cardPart("Variation", "Variation", {}, true)) {
                kit::sliderRow("Size", &brush.scaleJitter, 0.0f, 0.9f, "+/- %.2f", "How far their sizes differ");
                kit::sliderRow("Turn", &brush.yawJitter, 0.0f, 1.0f, "%.2f", "How far they are turned, each by chance");
                kit::sliderRow("Sink", &brush.sink, -2.0f, 2.0f, "%.2f m", "How deep they go into the ground. Below 0 they float.");
                kit::checkRow("Lie on slopes", &brush.alignToNormal, "They lean with the ground: right for rocks, wrong for what grows up");
                int seed = static_cast<int>(brush.seed);
                (void)kit::fieldRow("Seed", 90.0f);
                if (kit::typed("##seed", &seed)) {
                    brush.seed = static_cast<std::uint32_t>(std::max(seed, 0));
                }
                kit::rowTip("0 is new with every stroke. Any other lays them out the same each time.");
            }
            if (kit::cardPart("Where it may land", "Where it may land", {}, true)) {
                kit::sliderRow("Steepest", &brush.maxSlopeDegrees, 0.0f, 90.0f, "%.0f deg");
                kit::checkRow("Not in water", &brush.avoidWater);
                kit::checkRow("Not too close", &brush.avoidCollisions, "Keeps clear of what is there");
                if (brush.avoidCollisions) {
                    kit::sliderRow("Keeps clear", &brush.collisionPadding, 0.0f, 8.0f, "%.2f m");
                }
                kit::checkRow("Find a place", &brush.snapToValid, "One that can't land there goes to the nearest place it can");
                if (brush.snapToValid) {
                    kit::sliderRow("Looks within", &brush.snapSearchRadius, 1.0f, 80.0f, "%.0f m");
                }
            }
            kit::checkRow("Make a group", &editor.groupStrokes, "What one stroke lays down becomes one group");
        }
        // What the ghost says, here too: this is where somebody looks who wonders why nothing happens.
        const BrushPreview& preview = editor.preview();
        if (!preview.reason.empty() && !preview.placeable()) {
            kit::cardNote(kit::Tone::Warning, preview.reason);
        } else {
            kit::muted(named(previewSummary(preview)), true);
        }
    }
    kit::endCard();
}

void WorldEditPanel::drawSelection(app::Engine& engine, WorldEditor& editor) {
    scene::Composition* composition = engine.composition();
    const Selection& selection = editor.selection;
    const std::size_t count = composition == nullptr ? 0 : selection.size();
    if (!kit::beginCard({.id = "Selection", .title = "Selection", .state = {.text = count == 0 ? "Nothing" : count == 1 ? "1 object" : fmt::format("{} objects", count)}})) {
        kit::endCard();
        return;
    }
    if (count == 0) {
        kit::muted("Nothing is selected");
        kit::endCard();
        return;
    }
    const auto drawMany = [&] {
        // Over a copy: a click clears and refills the very list this walks.
        const std::vector<std::string> rows = selection.nodes();
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const scene::CompositionNode* node = composition->findNode(rows[i]);
            const bool group = node != nullptr && node->kind == scene::NodeKind::Group;
            const kit::RowMark marks[] = {{.id = "Frame", .glyph = kit::icon::kFrame, .tooltip = "Look at it"},
                                          {.id = "Leave it out", .glyph = kit::icon::kClose, .tooltip = "Leave it out of the selection"}};
            switch (kit::listRow(rows[i].c_str(), {.name = rows[i], .detail = group ? "group" : "", .chosen = rows.size() > 1 && rows[i] == selection.primary(), .first = i == 0, .icon = kit::icon::kBox},
                                 marks)) {
            case 0:
                editor.selection.set(rows[i]);
                frameSelectionRequested = true;
                break;
            case 1: editor.selection.toggle(rows[i]); break;
            case kit::kRowPressed: editor.selection.set(rows[i]); break;
            default: break;
            }
        }
    };
    if (count > 4) {
        if (kit::beginRows("##selected", 4.5f * kit::metrics().listRow)) {
            drawMany();
        }
        ImGui::EndChild();
    } else {
        drawMany();
    }
    if (selection.empty()) { // the last one was left out just now
        kit::endCard();
        return;
    }

    // Numeric transforms for the active object. Written through the editor so they are one undo
    // step each, exactly like a gizmo drag.
    const std::string& active = selection.primary();
    const scene::CompositionNode* node = composition->findNode(active);
    if (node != nullptr) {
        const auto read = [&](const char* field, glm::vec3 fallback) {
            const auto* p = engine.params().find("nodes/" + active + "/" + field);
            return p != nullptr ? glm::vec3(p->baseComponent(0), p->baseComponent(1), p->baseComponent(2))
                                : fallback;
        };
        glm::vec3 position = read("position", node->transform.position);
        glm::vec3 rotation = read("rotation", scene::eulerDegrees(node->transform.rotation));
        glm::vec3 scale = read("scale", node->transform.scale);
        (void)kit::fieldRow("Position");
        if (kit::numbers("##Position", &position.x, 3, -1.0e4f, 1.0e4f, "%.2f", 0.05f)) {
            editor.setSelectionPosition(engine, position);
        }
        (void)kit::fieldRow("Turn");
        if (kit::numbers("##Rotation", &rotation.x, 3, -360.0f, 360.0f, "%.1f", 0.5f)) {
            editor.setSelectionRotation(engine, rotation);
        }
        (void)kit::fieldRow("Scale");
        if (kit::numbers("##Scale", &scale.x, 3, 0.001f, 100.0f, "%.3f", 0.01f)) {
            editor.setSelectionScale(engine, scale);
        }
        const scene::WorldBounds bounds = composition->nodeBounds(active);
        if (bounds.valid) {
            const glm::vec3 size = bounds.size();
            kit::textRow("Size", fmt::format("{:.2f} x {:.2f} x {:.2f} m", size.x, size.y, size.z), kit::Tone::Muted);
        }
        if (!node->parent.empty()) {
            kit::textRow("In group", node->parent, kit::Tone::Muted);
        }
    }

    // Through the application's dispatcher, like the menu and the keyboard. A panel button with its
    // own route is a second implementation of the same action, and the one that drifts.
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    app::EditSystem* edits = editor.edits();
    const float left = ImGui::GetCursorPosX();
    const float edge = left + ImGui::GetContentRegionAvail().x;
    const auto beside = [&](const char* text) {
        ImGui::SameLine(0.0f, 6.0f);
        if (ImGui::GetCursorPosX() + kit::buttonSize(text).x > edge) {
            ImGui::NewLine();
        }
    };
    const auto act = [&](app::EditAction action, const char* text, const char* keys) {
        const bool can = edits != nullptr && edits->canExecute(action);
        if (kit::button(text, {.tooltip = keys}, can ? session::Gate::ok() : off("It can't be done with this."))) {
            static_cast<void>(edits->execute(action, engine));
        }
    };
    if (kit::button("Group", {.tooltip = "They move as one, and each can still be changed (Cmd+G)"}, selection.size() < 2 ? off("Choose two or more.") : session::Gate::ok())) {
        editor.groupSelection(engine);
    }
    beside("Ungroup");
    const bool anyGroup = std::any_of(selection.nodes().begin(), selection.nodes().end(), [&](const std::string& name) {
        const scene::CompositionNode* one = composition->findNode(name);
        return one != nullptr && one->kind == scene::NodeKind::Group;
    });
    if (kit::button("Ungroup", {}, anyGroup ? session::Gate::ok() : off("There is no group among them."))) {
        editor.ungroupSelection(engine);
    }
    beside("Duplicate");
    act(app::EditAction::Duplicate, "Duplicate", "Cmd+D");
    beside("Delete");
    act(app::EditAction::Delete, "Delete", nullptr);
    beside("Select none");
    if (kit::button("Select none")) {
        editor.selection.clear();
    }
    kit::endCard();
}

void WorldEditPanel::drawObjects(app::Engine& engine, WorldEditor& editor) {
    scene::Composition* composition = engine.composition();
    const std::size_t total = composition == nullptr ? 0 : composition->nodeCount();
    if (!kit::beginCard({.id = "Objects", .title = "Objects", .state = {.text = std::to_string(total)}})) {
        kit::endCard();
        return;
    }
    if (total == 0) {
        kit::muted("None");
        kit::endCard();
        return;
    }

    // Children by parent, once, rather than a scan of every node per row. A scene with four hundred
    // nodes would otherwise be a hundred and sixty thousand string comparisons a frame.
    std::unordered_map<std::string, std::vector<const scene::CompositionNode*>> children;
    std::vector<const scene::CompositionNode*> roots;
    std::size_t lockedCount = 0;
    for (const auto& node : composition->nodes()) {
        if (!node) {
            continue;
        }
        if (node->locked) {
            ++lockedCount;
        }
        if (node->parent.empty() || composition->findNode(node->parent) == nullptr) {
            roots.push_back(node.get());
        } else {
            children[node->parent].push_back(node.get());
        }
    }

    const float unlock = kit::metrics().valueAction + 6.0f;
    kit::searchBox("##objectfilter", "Find an object", objectFilter_, sizeof(objectFilter_), ImGui::GetContentRegionAvail().x - unlock);
    ImGui::SameLine(0.0f, 6.0f);
    // Locking is the one thing here that hides its own effect -- a locked object looks like any other in the viewport --
    // so there is a way back that does not need the row.
    const std::string unlockWords = fmt::format("Unlock all {} of them", lockedCount);
    if (kit::iconButton("Unlock all", kit::icon::kUnlocked, unlockWords.c_str(), lockedCount > 0 ? session::Gate::ok() : off("Nothing is locked."))) {
        std::vector<std::string> all;
        for (const auto& node : composition->nodes()) {
            if (node && node->locked) {
                all.push_back(node->name);
            }
        }
        editor.setNodesLocked(engine, all, false);
    }
    // The heroes, as a list of their own and not only as stars on the rows.
    //
    // Two reasons it cannot be rows alone. A hero has no appearance in the viewport beyond the mark
    // the editor draws, so "what is this world about, and in what order" has to be answerable
    // somewhere. And a hero can outlive its object -- a file written by hand, an object renamed or
    // deleted -- and one with no row would be a subject the director keeps travelling to that
    // nothing in the application can take back.
    // Only the ones that need it. Every hero standing on an object already has a star on its row,
    // and listing them again was the same information twice -- reported as redundant, and it was.
    //
    // What survives is the half the rows cannot do: a hero can outlive its object, when a file is
    // written by hand or a node is renamed or deleted. That hero has no row, so without this it is a
    // subject the director keeps travelling to that nothing in the application can take back. When
    // there are none -- the ordinary case -- nothing is drawn at all.
    std::vector<world::HeroPoint> orphans;
    for (const world::HeroPoint& hero : composition->heroes()) {
        if (composition->findNode(hero.name) == nullptr) {
            orphans.push_back(hero);
        }
    }
    if (!orphans.empty() && kit::cardPart("##heroes", "Heroes that are gone", {.text = std::to_string(orphans.size()),
                                                                              .tooltip = "The Auto-director still goes to them, and no object below can take them back"}, true)) {
        for (std::size_t i = 0; i < orphans.size(); ++i) {
            const world::HeroPoint& hero = orphans[i];
            const kit::RowMark marks[] = {{.id = "declared", .glyph = kit::icon::kStar, .tooltip = "No hero any more", .ink = palette().accent}};
            const std::string about = fmt::format("Importance {:.2f}, {:.0f} m tall, seen from {:.0f} m", hero.importance, hero.height, hero.preferredCameraDistance);
            if (kit::listRow(("hero" + std::to_string(i)).c_str(), {.name = hero.name, .first = i == 0, .tooltip = about.c_str()}, marks) == 0) {
                const std::vector<std::string> one{hero.name};
                editor.setNodesHero(engine, one, false);
            }
        }
    }

    const std::string primary = editor.selection.primary();
    if (primary.empty()) {
        scrolledTo_.clear();
    }
    const std::string filter = objectFilter_;
    const auto matches = [&](const std::string& name) {
        if (filter.empty()) {
            return true;
        }
        const auto lower = [](std::string t) {
            std::transform(t.begin(), t.end(), t.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            return t;
        };
        return lower(name).find(lower(filter)) != std::string::npos;
    };

    // The list an artist works in gets the height there is, and keeps a floor.
    const bool listOpen = kit::beginRows("##objects", std::max(ImGui::GetContentRegionAvail().y - 150.0f, 240.0f));
    // Recursive, and depth-limited for the same reason every other walk of this graph is: a scene
    // file can be hand-edited into a cycle, and a panel that recurses forever takes the app with it.
    const std::function<void(const scene::CompositionNode&, int)> row = [&](const scene::CompositionNode& node,
                                                                           int depth) {
        const auto kids = children.find(node.name);
        const bool hasKids = kids != children.end() && !kids->second.empty();
        // A filter narrows what you are *looking* for; it should not hide what you have *got*.
        // Selecting something in the viewport while a filter is applied used to leave the list
        // showing no selected row at all, which reads as the click having failed.
        const bool isSelected = editor.selection.contains(node.name);
        const bool showSelf = matches(node.name) || isSelected;
        ImGui::PushID(node.name.c_str());

        if (showSelf) {
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const float inset = 20.0f + static_cast<float>(depth) * 12.0f;
            const float high = kit::metrics().listRow;
            // What is behind the chevron is this object's settings: the row stays one line.
            bool open = expanded_.contains(node.name);
            ImGui::SetCursorScreenPos(ImVec2(at.x + inset - 20.0f, at.y));
            if (ImGui::InvisibleButton("##open", ImVec2(18.0f, high), ImGuiButtonFlags_EnableNav)) {
                open = !open;
                if (open) {
                    expanded_.insert(node.name);
                } else {
                    expanded_.erase(node.name);
                }
            }
            tip("Its place in a group, its particles, and what it is worth to the Auto-director");
            kit::markAt(ImGui::GetWindowDrawList(), ImVec2(at.x + inset - 12.0f, at.y + high * 0.5f), open ? kit::icon::kChevronDown : kit::icon::kChevronRight,
                        ImGui::GetColorU32(palette().textMuted), 12.0f);
            ImGui::SetCursorScreenPos(ImVec2(at.x + inset, at.y));

            const bool visible = node.visibleParam != nullptr ? node.visibleParam->base() : node.visible;
            // A hero is what the Auto-director travels towards and what a reaction profile answers
            // the music through (ADR-072/074). Declaring one describes an object that is already
            // placed -- nothing moves, resizes or relights -- and what it is worth is measured from
            // the object itself.
            const bool hero = nodeIsHero(*composition, node.name);
            const kit::RowMark marks[] = {
                {.id = "eye", .glyph = visible ? kit::icon::kShown : kit::icon::kHidden, .tooltip = visible ? "Hide" : "Show", .ink = visible ? 0 : palette().text},
                {.id = "lock", .glyph = node.locked ? kit::icon::kLock : kit::icon::kUnlocked, .tooltip = node.locked ? "Unlock: clicks can choose it again" : "Lock: clicks and boxes pass it by",
                 .ink = node.locked ? palette().text : 0},
                {.id = "hero", .glyph = kit::icon::kStar, .tooltip = hero ? "No hero any more" : "Make it a hero: the Auto-director goes to it, and it can answer the music", .ink = hero ? palette().accent : 0},
            };
            const std::string held = node.kind == scene::NodeKind::Group && hasKids ? std::to_string(kids->second.size()) : std::string();
            // A locked row is muted and does nothing when clicked: a lock means "this is not chosen".
            const int pressed = kit::listRow("row", {.name = node.name, .detail = held, .chosen = isSelected, .first = true, .tone = node.locked || !visible ? kit::Tone::Muted : kit::Tone::Plain,
                                                     .icon = kit::icon::kBox}, marks);
            const std::vector<std::string> one{node.name};
            if (pressed == 0) {
                editor.setNodesVisible(engine, one, !visible);
            } else if (pressed == 1) {
                editor.setNodesLocked(engine, one, !node.locked);
            } else if (pressed == 2) {
                editor.setNodesHero(engine, one, !hero);
            } else if (pressed == kit::kRowPressed && !node.locked) {
                if (ImGui::GetIO().MouseClickedLastCount[ImGuiMouseButton_Left] == 2) {
                    // Go and look at it. The selection is replaced rather than added to: a double-click is about *this*
                    // object.
                    editor.selection.set(node.name);
                    frameSelectionRequested = true;
                } else if (ImGui::GetIO().KeyShift) {
                    editor.selection.toggle(node.name);
                } else {
                    editor.selection.set(node.name);
                }
            }
            // Bring a selection made elsewhere into view. After the row, so the scroll target is
            // the row that was just laid out; only for the primary, so a box-select of forty
            // objects does not fight itself for the viewport.
            if (isSelected && !primary.empty() && node.name == primary && scrolledTo_ != primary) {
                ImGui::SetScrollHereY(0.5f);
                scrolledTo_ = primary;
            }
            if (ImGui::IsItemHovered()) {
                setHoverCursor(node.locked ? ImGuiMouseCursor_NotAllowed : ImGuiMouseCursor_Hand);
            }
            // The row's context menu, inside this row's `PushID`. Offered on a locked row too, which the left click is
            // not: the one thing you most need to do to a locked object is unlock it.
            if (ContextMenu menu("##rowmenu"); menu) {
                static_cast<void>(worldObjectMenuBody(engine, editor, node.name,
                                                      WorldMenuHost{.frameSelection = &frameSelectionRequested}));
            }
            ImGui::SetCursorScreenPos(ImVec2(at.x, ImGui::GetCursorScreenPos().y));
            if (open) {
                ImGui::Indent(inset);
                drawObjectSettings(engine, editor, node.name);
                ImGui::Unindent(inset);
            }
        }

        if (hasKids && depth < 12) {
            for (const scene::CompositionNode* child : kids->second) {
                if (child != nullptr) {
                    row(*child, showSelf ? depth + 1 : depth);
                }
            }
        }
        ImGui::PopID();
    };
    for (const scene::CompositionNode* node : roots) {
        if (listOpen && node != nullptr) {
            row(*node, 0);
        }
    }
    ImGui::EndChild();
    kit::endCard();
}

// What a hero is worth and where the camera should look at it.
//
// These three numbers decided every directed shot and could only be reached by hand-editing the
// scene file: importance chooses the subject, the aim offset says where *on* an object the camera
// points, and the stand-off is how far away it stops -- which is the difference between a shot of a
// tree and a shot from inside one.
//
// The offset is expressed against the object rather than in world space, because that is how it is
// thought about ("a bit above the base") and because a hero follows its object (ADR-106): storing
// the absolute position and showing the difference keeps one source of truth and lets the number
// stay meaningful when the object moves.
// Where a child sits relative to the thing it is attached to (ADR-188).
//
// Shown for any node with a parent, and silent for one without -- a root node has no offset, and a
// control reading "0, 0, 0 from nothing" would be worse than no control.
//
// It writes the node's local position through `setNodePosition`, which is the same path the gizmo
// and the arrow keys use: parameter base and authored transform together, so the edit is undoable,
// saveable and survives a rebuild. Writing the world position instead would be the derived-copy
// mistake this project has made repeatedly -- the flattener recomputes world from parent x local on
// the next update and the edit would last exactly one frame.
void WorldEditPanel::drawParentOffset(app::Engine& engine, WorldEditor& editor, const std::string& node) {
    scene::Composition* composition = engine.composition();
    if (composition == nullptr) {
        return;
    }
    const scene::CompositionNode* child = composition->findNode(node);
    if (child == nullptr || child->parent.empty()) {
        return;
    }
    const bool parentExists = composition->findNode(child->parent) != nullptr;

    kit::textRow("Hangs on", parentExists ? child->parent : child->parent + ", which is not there", parentExists ? kit::Tone::Plain : kit::Tone::Bad);

    glm::vec3 local = child->transform.position;
    (void)kit::fieldRow("Offset");
    const bool edited = kit::numbers("##offset", &local.x, 3, -1000.0f, 1000.0f, "%.2f", 0.01f);
    const std::string about = "Meters from " + child->parent + ". It goes along when that moves. The line and the cross in the viewport mark the same.";
    tip(about.c_str());
    // One undo step per drag, not per frame. The same `beginDrag` / `commitDrag` the gizmo uses,
    // rather than a second mechanism beside it: the drag opens a command, writes through it for as
    // long as the mouse is down, and closes it once on release.
    if (ImGui::IsItemActivated()) {
        editor.history().beginDrag(engine, fmt::format("Offset {}", node),
                                   ui::transformParamPaths(std::array<std::string, 1>{node}),
                                   std::vector<std::string>{node});
    }
    if (edited) {
        ui::setNodePosition(engine, node, local);
    }
    if (ImGui::IsItemDeactivatedAfterEdit() && editor.history().dragging()) {
        editor.history().commitDrag(engine);
    }
}

// The emitter's own shape, for a `particles` node.
//
// There was no UI for any of this. A particle emitter's radius, spawn rate, spread and size were
// reachable only as raw rows in the Parameters list -- and only at the Intermediate authoring layer
// or above, because `particles/` is not a Beginner prefix, so at the default layer they were not
// visible anywhere in the application at all. "Where do I set the width of the beam" had no answer.
//
// What is edited is the parameter, which is a MULTIPLIER over the authored value
// (`extent = rest.extent * param`, scene/particles.cpp). The control shows metres, because a
// multiplier is not what anybody is thinking in: the number typed is the radius the emitter will
// have, and the multiplier it implies is written underneath. The authored value stays where the
// scene put it, so this is a live adjustment rather than a re-authoring -- which is also the only
// form the undo system supports, since `EditCommand` carries parameter changes and whole nodes but
// has no entry for "a node's payload changed".
void WorldEditPanel::drawParticleSettings(app::Engine& engine, WorldEditor& editor, const std::string& node) {
    scene::Composition* composition = engine.composition();
    if (composition == nullptr) {
        return;
    }
    const scene::CompositionNode* object = composition->findNode(node);
    if (object == nullptr || object->kind != scene::NodeKind::Particles) {
        return;
    }
    const scene::ParticleSystem& rest = object->particles;
    const std::string base = "particles/" + node + "/";

    // One undo step per drag, the same coalescing the gizmo and the parent offset use.
    const auto drag = [&](const char* leaf, const char* label, float value, float lo, float hi,
                          const char* fmt, const char* about) -> std::optional<float> {
        params::IParameter* p = engine.params().find(base + leaf);
        if (p == nullptr) {
            return std::nullopt;
        }
        (void)kit::fieldRow(label);
        float v = value;
        const bool edited = kit::slider((std::string("##") + label).c_str(), &v, lo, hi, fmt);
        kit::rowTip(about);
        if (ImGui::IsItemActivated()) {
            editor.history().beginDrag(engine, fmt::format("{} {}", label, node),
                                       std::vector<std::string>{base + leaf},
                                       std::vector<std::string>{node});
        }
        if (ImGui::IsItemDeactivatedAfterEdit() && editor.history().dragging()) {
            editor.history().commitDrag(engine);
        }
        return edited ? std::optional<float>(v) : std::nullopt;
    };

    // Named here rather than by exporting `shapeName` out of composition.cpp for a label: the
    // serialiser's spelling is a file format and this is a caption, and tying the two together
    // would mean a rename in one silently changing the other.
    const char* shape = "Emitter";
    switch (rest.shape) {
    case scene::EmitterShape::Point: shape = "Point"; break;
    case scene::EmitterShape::Sphere: shape = "Sphere"; break;
    case scene::EmitterShape::Disc: shape = "Disc"; break;
    case scene::EmitterShape::Box: shape = "Box"; break;
    case scene::EmitterShape::Spline: shape = "A path"; break;
    }
    kit::textRow("Comes from", shape);

    // Radius in metres, and metres are what it writes.
    //
    // This control used to write a *multiplier* over the scene's value while displaying metres, and
    // that is the defect this panel was reported for: the owner set the tractor beam to 0.42 m and
    // the project file kept `particles/visitor-beam/extent: 0.0538`, a number that means nothing
    // without the 7.8 in the scene file beside it -- and that the beam lab, correctly, read as
    // residue. The parameter is now absolute and seeded from the scene, like `spread` two controls
    // down, so what the slider says is what the file holds. The proportions of a box emitter are
    // still the scene's (`particleExtentFromRadius`); only the size is this control's.
    if (params::IParameter* p = engine.params().find(base + "extent")) {
        const float metres = p->finalComponent(0);
        const float top = std::max(rest.extent.x, metres) * 8.0f;
        if (const auto edited = drag("extent", "Radius", metres, 0.01f, std::max(top, 1.0f), "%.2f m",
                                     "How far it reaches from its middle")) {
            const glm::vec3 want = scene::particleExtentFromRadius(rest.extent, *edited);
            ui::setBaseComponents(engine, base + "extent", {want.x, want.y, want.z});
        }
    }
    if (params::IParameter* p = engine.params().find(base + "spawnRate")) {
        if (const auto edited = drag("spawnRate", "New ones", p->finalComponent(0), 0.0f, 20000.0f,
                                     "%.0f /s", "How many come out every second")) {
            ui::setBaseComponents(engine, base + "spawnRate", {*edited});
        }
    }
    if (params::IParameter* p = engine.params().find(base + "spread")) {
        if (const auto edited = drag("spread", "Spread", p->finalComponent(0), 0.0f, 3.2f, "%.2f rad",
                                     "How wide they fan out. 0 is straight.")) {
            ui::setBaseComponents(engine, base + "spread", {*edited});
        }
    }
    if (params::IParameter* p = engine.params().find(base + "size")) {
        if (const auto edited = drag("size", "Size", p->finalComponent(0), 0.01f, 8.0f, "%.2fx",
                                     "Times their own size")) {
            ui::setBaseComponents(engine, base + "size", {*edited});
        }
    }
    // ADR-520: the weather controls, from the shared table. Collapsed by default because most
    // particle systems are not weather and a section that is always open pushes the four controls
    // above it off the top of a short panel -- but present for every system, not only for the ones
    // currently using them, because a control that appears only once the effect is already working
    // cannot be how the effect is turned on.
    if (kit::cardPart("weather", "Weather and life")) {
        for (const ParticleWeatherRow& row : particleWeatherRows()) {
            params::IParameter* p = engine.params().find(base + row.leaf);
            if (p == nullptr) {
                continue;
            }
            if (const auto edited = drag(row.leaf, named(row.label).c_str(), p->finalComponent(0), row.lo, row.hi, row.fmt, row.tip)) {
                ui::setBaseComponents(engine, base + row.leaf, {*edited});
            }
        }
    }
}

void WorldEditPanel::drawObjectSettings(app::Engine& engine, WorldEditor& editor, const std::string& node) {
    scene::Composition* composition = engine.composition();
    if (composition == nullptr) {
        return;
    }
    // ---- the tie to a parent (ADR-188) ---------------------------------------------------------
    //
    // Drawn before the hero controls and outside their gate, because it applies to a different and
    // much larger set of objects. A spore emitter parented to the cap it falls from is not a hero
    // and never will be, and its offset from that cap was the one number about it that mattered and
    // the one number no panel showed -- reported as "I have no way to change the offset position of
    // spores to their parent in the UI", after two rounds of the same emitter being misaligned.
    //
    // The number edited is the node's *local* position, which is exactly what parenting means: the
    // world position is the parent's transform times this. So an offset typed here survives the
    // parent moving, which is the whole reason the emitter was parented rather than placed.
    drawParentOffset(engine, editor, node);
    drawParticleSettings(engine, editor, node);

    const auto& heroes = composition->heroes();
    const auto it = std::find_if(heroes.begin(), heroes.end(),
                                 [&](const world::HeroPoint& h) { return h.name == node; });
    if (it == heroes.end()) {
        kit::textRow("Hero", "No", kit::Tone::Muted); // an empty place would read as a broken one
        return;
    }
    world::HeroPoint hero = *it;
    const scene::CompositionNode* object = composition->findNode(node);
    const glm::vec3 origin =
        object != nullptr ? composition->nodeWorldTransform(*object).position : glm::vec3(0.0f);

    // One undo step per drag, not per frame: the same coalescing the gizmo uses.
    auto beginDrag = [&] {
        if (ImGui::IsItemActivated()) {
            heroBeforeDrag_ = *it;
        }
    };
    auto endDrag = [&] {
        if (ImGui::IsItemDeactivatedAfterEdit() && heroBeforeDrag_) {
            editor.recordHeroEdit(engine, *heroBeforeDrag_, hero);
            heroBeforeDrag_.reset();
        }
    };
    bool changed = false;

    const bool subject = !heroes.empty() && heroes.front().name == node;
    (void)kit::fieldRow("Importance");
    changed |= kit::slider("##importance", &hero.importance, 0.0f, 1.0f, "%.2f");
    beginDrag();
    tip(subject ? "This is the subject: the most important one gets the builds and the drops." : "The most important one is the subject, and gets the builds and the drops. This is not it.");
    endDrag();

    glm::vec3 offset = hero.position - origin;
    (void)kit::fieldRow("Look at");
    changed |= kit::numbers("##aim", &offset.x, 3, -1000.0f, 1000.0f, "%.2f", 0.05f);
    beginDrag();
    tip("Where on it the camera looks, in meters from its own middle. The mark in the viewport is this point.");
    endDrag();
    hero.position = origin + offset;

    (void)kit::fieldRow("Seen from");
    changed |= kit::number("##stand-off", &hero.preferredCameraDistance, 0.5f, 5000.0f, "%.1f m", 90.0f, 0.25f);
    beginDrag();
    tip("How far from it the camera stops. More when a shot ends up inside it.");
    endDrag();
    // A hero that activates closer than the camera is meant to stand never activates on the shot
    // designed for it, and `validate()` refuses it -- so the reach follows the stand-off up rather
    // than the edit being rejected under the mouse. Three times, the ratio the authored heroes use.
    hero.activationRadius = std::max(hero.activationRadius, hero.preferredCameraDistance * 3.0f);

    if (changed) {
        // Straight to the composition while the mouse is down: the mark, the clearance field and
        // the obstacles all follow immediately, and the directed shot is re-cut once the drag
        // settles rather than sixty times a second (ADR-106's debounce).
        if (auto ok = composition->editHero(node, hero); !ok) {
            avgen::log::warn("hero '{}': {}", node, ok.error().message);
        }
    }
    kit::textRow("Size", fmt::format("{:.0f} m tall, {:.0f} m across", hero.height, hero.radius * 2.0f), kit::Tone::Muted);
    kit::rowTip("As it was when it got its star. Take the star off and put it back to measure again.");
}

void WorldEditPanel::drawHistory(app::Engine& engine, WorldEditor& editor) {
    app::EditSystem* edits = editor.edits();
    if (edits == nullptr) {
        return;
    }
    // The application's history, not this editor's: every edit it has made, whoever made it.
    const EditHistory& history = edits->history();
    const std::vector<std::string> done = history.labels();      // oldest first
    const std::vector<std::string> ahead = history.redoLabels(); // next to redo first
    const std::size_t here = done.size();
    if (!kit::beginCard({.id = "History", .title = "History", .state = {.text = done.empty() && ahead.empty() ? "Nothing yet" : std::to_string(done.size())}})) {
        kit::endCard();
        return;
    }
    // Through `execute`, the same call the menu and the keyboard make.
    const auto button = [&](app::EditAction action, const char* icon) {
        const std::string words = edits->menuLabel(action);
        const float half = std::floor((ImGui::GetContentRegionAvail().x - (action == app::EditAction::Undo ? 6.0f : 0.0f)) * (action == app::EditAction::Undo ? 0.5f : 1.0f));
        if (kit::button((words + "###" + (action == app::EditAction::Undo ? "undo" : "redo")).c_str(), {.icon = icon, .tooltip = words.c_str(), .width = half},
                        edits->canExecute(action) ? session::Gate::ok() : off("There is nothing to do."))) {
            static_cast<void>(edits->execute(action, engine));
        }
    };
    button(app::EditAction::Undo, kit::icon::kUndo);
    ImGui::SameLine(0.0f, 6.0f);
    button(app::EditAction::Redo, kit::icon::kRedo);

    // One list, oldest at the bottom, with the document's place marked, and every row goes there. A click runs the undos
    // or redos it would have taken by hand, so nothing here can reach a state that stepping could not.
    std::optional<std::size_t> jump;
    if (!(done.empty() && ahead.empty()) && kit::beginRows("##history", 8.5f * kit::metrics().listRow)) {
        bool first = true;
        const auto line = [&](std::size_t depth, const std::string& words, bool current, bool muted, const char* about) {
            ImGui::PushID(static_cast<int>(depth));
            if (kit::listRow("step", {.name = words, .chosen = current, .first = first, .tooltip = current ? nullptr : about, .tone = muted ? kit::Tone::Muted : kit::Tone::Plain}) == kit::kRowPressed) {
                jump = depth;
            }
            ImGui::PopID();
            first = false;
        };
        for (std::size_t i = ahead.size(); i-- > 0;) {
            line(here + i + 1, ahead[i], false, true, "Redo up to here");
        }
        for (std::size_t i = done.size(); i-- > 0;) {
            line(i + 1, done[i], i + 1 == here, false, "Undo back to here");
        }
        // Only the beginning of what is kept: the oldest steps fall off.
        if (!done.empty()) {
            line(0, "As far back as it goes", false, true, "Undo all of it");
        }
    }
    if (!(done.empty() && ahead.empty())) {
        ImGui::EndChild();
    }
    if (jump) {
        static_cast<void>(edits->jumpTo(*jump, engine));
    }
    kit::endCard();
}

} // namespace avgen::ui
