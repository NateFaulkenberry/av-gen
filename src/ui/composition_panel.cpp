#include "ui/composition_panel.hpp"

#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/menu.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"

#include <fmt/format.h>
#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace avgen::ui {

namespace {

void copyInto(char* buffer, std::size_t size, const std::string& text) {
    const std::size_t n = std::min(text.size(), size - 1);
    std::memcpy(buffer, text.data(), n);
    buffer[n] = '\0';
}

std::string clock(double seconds) {
    const int whole = static_cast<int>(seconds);
    const int part = static_cast<int>(std::floor((seconds - whole) * 100.0));
    return part == 0 ? fmt::format("{}:{:02}", whole / 60, whole % 60) : fmt::format("{}:{:02}.{:02}", whole / 60, whole % 60, part);
}

// When it is in the picture.
std::string shownFor(const comp::Layer& layer) {
    if (layer.endTime > layer.startTime) {
        return clock(layer.startTime) + " to " + clock(layer.endTime);
    }
    return layer.startTime > 0.0 ? "From " + clock(layer.startTime) : std::string("Always");
}

const char* mark(const comp::Layer& layer) {
    switch (layer.kind()) {
    case comp::LayerKind::Text: return kit::icon::kText;
    case comp::LayerKind::Picture: return kit::icon::kImage;
    case comp::LayerKind::Shape: break;
    }
    return kit::icon::kStop;
}

} // namespace

// A row whose value can have keys: its control, and the key mark at its end.
template <typename Draw>
void CompositionPanel::keyed(app::Engine& engine, const char* label, const std::string& path, const Draw& draw, const char* tip) {
    (void)kit::fieldRow(label);
    const float side = kit::metrics().valueAction;
    const float gap = 4.0f;
    ImGui::SetNextItemWidth(std::max(40.0f, ImGui::CalcItemWidth() - side - gap));
    ImGui::BeginGroup();
    draw();
    ImGui::EndGroup();
    kit::rowTip(tip);
    ImGui::SameLine(0.0f, gap);
    const params::Track* track = engine.timeline().findTrack(path);
    const bool automated = engine.timeline().isAutomated(path);
    const auto now = [&](const params::Key& k) { return std::abs(k.time - track->localTime(engine.timelineClock().at(track->timeBase))) < 1e-3; };
    const bool here = track != nullptr && std::ranges::any_of(track->keys, now);
    if (kit::keyButton(("key/" + path).c_str(), here ? kit::KeyMark::Here : automated ? kit::KeyMark::Elsewhere : kit::KeyMark::None,
                       here        ? "There is a key at the playhead. Click to set it to this value."
                       : automated ? "This value has keys. Click to add one at the playhead."
                                   : "Add a key at the playhead")) {
        engine.recordKey(path);
    }
}

void CompositionPanel::draw(app::Engine& engine) {
    // The inspector edits authored fields; the sliders in the Parameters panel, the timeline and
    // the modulation routes all write through the parameters. Pulling first is what keeps the two
    // views of the same value from disagreeing, in either direction.
    takeChosen(engine);
    engine.layers().pullAuthored();

    drawToolbar(engine);
    if (!pictureError_.empty()) {
        kit::cardNote(kit::Tone::Bad, pictureError_);
    }
    drawList(engine);
    if (comp::Layer* layer = engine.layers().find(selected_)) {
        drawInspector(engine, *layer);
    }
    if (stats != nullptr) {
        if (kit::beginCard({.id = "Drawing", .title = "Drawing them", .state = {.text = stats->gpuMs >= 0.0 ? fmt::format("{:.2f} ms", stats->gpuMs) : std::string()},
                            .startsOpen = false})) {
            kit::textRow("Layers", std::to_string(stats->layers));
            kit::textRow("Draws", std::to_string(stats->draws));
            kit::textRow("Parts", std::to_string(stats->items));
            kit::textRow("Letters", std::to_string(stats->glyphs));
        }
        kit::endCard();
    }
}

void CompositionPanel::drawToolbar(app::Engine& engine) {
    if (kit::button("Add layer", {.icon = kit::icon::kAdd})) {
        ImGui::OpenPopup("addlayer");
    }
    if (const kit::MenuLook look; ImGui::BeginPopup("addlayer")) {
        if (ImGui::MenuItem("Text")) {
            // A default string rather than an empty one: an empty text layer looks like a bug.
            selected_ = engine.addTextLayer("Your words here", engine.timelineClock().seconds).id;
        }
        if (ImGui::MenuItem("Rectangle")) {
            selected_ = engine.addShapeLayer(comp::ShapeKind::Rectangle).id;
        }
        if (ImGui::MenuItem("Ellipse")) {
            selected_ = engine.addShapeLayer(comp::ShapeKind::Ellipse).id;
        }
        if (ImGui::MenuItem("Line")) {
            selected_ = engine.addShapeLayer(comp::ShapeKind::Line).id;
        }
        if (ImGui::MenuItem("Picture...")) {
            ask(0);
        }
        ImGui::EndPopup();
    }
    const int whole = static_cast<int>(engine.timelineClock().seconds);
    const std::string now = fmt::format("{}:{:05.2f}", whole / 60, engine.timelineClock().seconds - 60.0 * (whole / 60));
    kit::sameLineRight(ImGui::CalcTextSize(now.c_str()).x + 12.0f);
    ImGui::AlignTextToFramePadding();
    kit::monoText(now, palette().textMuted);

    // Tracks pointing at parameters this build does not have. Silence here is what made two
    // earlier features do nothing without saying so (ADR-075, ADR-080), so it is on screen.
    const auto& unbound = engine.timeline().unboundTargets();
    if (!unbound.empty()) {
        std::string names;
        for (std::size_t i = 0; i < unbound.size() && i < 6; ++i) {
            names += (i == 0 ? "" : ", ") + unbound[i];
        }
        kit::cardNote(kit::Tone::Warning, fmt::format("{} on the timeline move{} a value that is not there: {}{}",
                                                      unbound.size() == 1 ? "1 track" : std::to_string(unbound.size()) + " tracks",
                                                      unbound.size() == 1 ? "s" : "", names, unbound.size() > 6 ? ", ..." : ""));
    }
}

void CompositionPanel::drawList(app::Engine& engine) {
    comp::LayerStack& stack = engine.layers();
    const std::size_t count = stack.size();
    std::uint32_t remove = 0;
    std::uint32_t duplicate = 0;
    int dragFrom = -1;
    int dragTo = -1;

    const std::string state = count > 1 ? fmt::format("{}, top one in front", count) : std::to_string(count);
    if (kit::beginCard({.id = "Layers", .title = "Layers", .state = {.text = state}})) {
        // Top of the list is the top of the stack, which is how every compositor reads.
        const float rowHeight = kit::metrics().listRow;
        if (count == 0) {
            kit::muted("No layers");
        } else if (kit::beginRows("layers", rowHeight * 9.5f)) {
            for (std::size_t row = 0; row < count; ++row) {
                const std::size_t index = count - 1 - row;
                comp::Layer* layer = stack.at(index);
                if (layer == nullptr) {
                    continue;
                }
                ImGui::PushID(static_cast<int>(layer->id));
                const bool live = layer->enabled && layer->liveAt(engine.timelineClock().seconds);
                const std::string when = shownFor(*layer);
                // Nothing to do when its box is pressed: the stack skips a layer that is off when it builds the frame.
                if (kit::listRow(layer->name.c_str(), {.name = layer->name, .detail = when, .chosen = selected_ == layer->id, .first = row == 0,
                                                       .tone = live ? kit::Tone::Plain : kit::Tone::Muted, .icon = mark(*layer),
                                                       .ticked = &layer->enabled}) == kit::kRowPressed) {
                    selected_ = layer->id;
                }
                if (ImGui::IsItemHovered()) {
                    setHoverCursor(ImGuiMouseCursor_ResizeAll);
                }
                // Drag to reorder. Layer order is compositing order, so this is the one gesture that
                // changes what is in front of what.
                if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceNoDisableHover)) {
                    const int payload = static_cast<int>(index);
                    ImGui::SetDragDropPayload("avgen.layer", &payload, sizeof(payload));
                    ImGui::TextUnformatted(layer->name.c_str());
                    ImGui::EndDragDropSource();
                }
                if (ImGui::BeginDragDropTarget()) {
                    if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("avgen.layer")) {
                        dragFrom = *static_cast<const int*>(payload->Data);
                        dragTo = static_cast<int>(index);
                    }
                    ImGui::EndDragDropTarget();
                }
                if (const kit::MenuLook look; ImGui::BeginPopupContextItem("layermenu")) {
                    if (ImGui::MenuItem("Duplicate")) {
                        duplicate = layer->id;
                    }
                    if (ImGui::MenuItem("Delete")) {
                        remove = layer->id;
                    }
                    ImGui::EndPopup();
                }
                ImGui::PopID();
            }
        }
        if (count != 0) {
            ImGui::EndChild();
        }

        const int index = stack.indexOf(selected_);
        const auto when = [](bool can, const char* why) { return can ? session::Gate::ok() : session::Gate{session::GateState::Disabled, why, {}}; };
        const bool any = index >= 0;
        const char* const choose = "Choose a layer first.";
        ImGui::Dummy(ImVec2(0.0f, 2.0f));
        if (kit::iconButton("Up", kit::icon::kUp, "In front of the next one", when(any && index + 1 < static_cast<int>(count), any ? "It is in front of all the others." : choose))) {
            stack.moveTo(selected_, static_cast<std::size_t>(index) + 1);
        }
        ImGui::SameLine();
        if (kit::iconButton("Down", kit::icon::kDown, "Behind the next one", when(index > 0, any ? "It is behind all the others." : choose))) {
            stack.moveTo(selected_, static_cast<std::size_t>(index) - 1);
        }
        ImGui::SameLine();
        if (kit::iconButton("Duplicate", kit::icon::kCopy, "Duplicate", when(any, choose))) {
            duplicate = selected_;
        }
        ImGui::SameLine();
        if (kit::iconButton("Delete", kit::icon::kTrash, "Delete", when(any, choose))) {
            remove = selected_;
        }
    }
    kit::endCard();

    if (dragFrom >= 0 && dragTo >= 0 && dragFrom != dragTo) {
        if (comp::Layer* moving = stack.at(static_cast<std::size_t>(dragFrom))) {
            stack.moveTo(moving->id, static_cast<std::size_t>(dragTo));
        }
    }
    if (duplicate != 0) {
        if (const comp::Layer* copy = engine.duplicateLayer(duplicate)) {
            selected_ = copy->id;
        }
    }
    if (remove != 0) {
        engine.removeLayer(remove);
        if (selected_ == remove) {
            selected_ = stack.empty() ? 0 : stack.at(stack.size() - 1)->id;
        }
    }
}

void CompositionPanel::drawName(comp::Layer& layer) {
    (void)kit::fieldRow("Name");
    if (ImGui::InputText("##name", nameBuffer_, sizeof(nameBuffer_))) {
        layer.name = nameBuffer_;
    } else if (!ImGui::IsItemActive() && layer.name != nameBuffer_) {
        copyInto(nameBuffer_, sizeof(nameBuffer_), layer.name); // ADR-3393: an agent or an undo renamed it
    }
}

void CompositionPanel::drawInspector(app::Engine& engine, comp::Layer& layer) {
    if (bufferOwner_ != layer.id) {
        bufferOwner_ = layer.id;
        copyInto(nameBuffer_, sizeof(nameBuffer_), layer.name);
        if (auto* text = dynamic_cast<comp::TextLayer*>(&layer)) {
            copyInto(textBuffer_, sizeof(textBuffer_), text->text());
        }
    }

    if (auto* text = dynamic_cast<comp::TextLayer*>(&layer)) {
        drawTextInspector(engine, *text);
    } else if (auto* shape = dynamic_cast<comp::ShapeLayer*>(&layer)) {
        drawShapeInspector(engine, *shape);
    } else if (auto* picture = dynamic_cast<comp::PictureLayer*>(&layer)) {
        drawPictureInspector(engine, *picture);
    }

    if (kit::beginCard({.id = "Place", .title = "Place"})) {
        keyed(engine, "Position", layer.parameterPath("position"),
              [&] { kit::numbers("##position", &layer.position.x, 2, -4.0f, 5.0f, "%.3f", 0.002f); },
              "Part of the picture, from its bottom left. 0.5 and 0.5 is the middle at every size.");
        keyed(engine, "Turn", layer.parameterPath("rotation"),
              [&] { kit::slider("##rotation", &layer.rotation, -180.0f, 180.0f, "%.1f", 0, {-3600.0f, 3600.0f}); }, "Degrees");
        keyed(engine, "Scale", layer.parameterPath("scale"), [&] { kit::numbers("##scale", &layer.scale.x, 2, 0.0f, 20.0f, "%.3f", 0.005f); });
        keyed(engine, "Anchor", layer.parameterPath("anchor"), [&] { kit::numbers("##anchor", &layer.anchor.x, 2, -2.0f, 3.0f, "%.3f", 0.005f); },
              "What it turns and scales about, as a part of its own box");
    }
    kit::endCard();

    if (kit::beginCard({.id = "Timing", .title = "Timing", .state = {.text = shownFor(layer)}})) {
        const auto at = [&](const char* label, const char* id, const char* now, double& seconds, const char* tip) {
            (void)kit::fieldRow(label);
            auto value = static_cast<float>(seconds);
            if (kit::number(id, &value, 0.0f, 100000.0f, "%.2f s", 92.0f, 0.02f)) {
                seconds = std::max(0.0f, value);
            }
            kit::rowTip(tip);
            ImGui::SameLine();
            if (kit::button(now)) {
                seconds = engine.timelineClock().seconds;
            }
        };
        at("Start", "##in", "Now##in", layer.startTime, nullptr);
        at("End", "##out", "Now##out", layer.endTime, "Not after the start: it stays to the end");
        int blend = static_cast<int>(layer.blend);
        static constexpr const char* kBlends[] = {"Normal", "Add", "Screen", "Multiply"};
        (void)kit::fieldRow("Blend");
        if (kit::beginCombo("##blend", kBlends[std::clamp(blend, 0, 3)])) {
            for (int i = 0; i < 4; ++i) {
                if (ImGui::Selectable(kBlends[i], i == blend)) {
                    layer.blend = static_cast<comp::BlendMode>(i);
                }
            }
            ImGui::EndCombo();
        }
    }
    kit::endCard();

    // Every edit above writes the authored field; this is where it reaches the parameter, which is
    // what the renderer, the timeline and the modulation routes all read.
    layer.pushAuthored();
}

void CompositionPanel::ask(std::uint32_t layer) {
    pictureError_.clear();
    if (choosePicture) {
        auto chosen = std::make_shared<std::pair<std::uint32_t, std::string>>(layer, std::string{});
        chosen_ = chosen;
        choosePicture([chosen](std::string path) { chosen->second = std::move(path); });
    }
}

void CompositionPanel::takeChosen(app::Engine& engine) {
    if (chosen_ == nullptr || chosen_->second.empty()) {
        return;
    }
    const auto [layer, path] = *std::exchange(chosen_, nullptr);
    if (layer == 0) {
        if (auto made = engine.addPictureLayer(path)) {
            selected_ = (*made)->id;
        } else {
            pictureError_ = made.error().message;
        }
    } else if (auto r = engine.setLayerPicture(layer, path); !r) {
        pictureError_ = r.error().message;
    }
}

void CompositionPanel::drawPictureInspector(app::Engine& engine, comp::PictureLayer& picture) {
    if (kit::beginCard({.id = "Picture", .title = "Picture"})) {
        drawName(picture);
        (void)kit::fieldRow("File");
        const float change = kit::buttonSize("Change...").x + ImGui::GetStyle().ItemSpacing.x;
        ImGui::AlignTextToFramePadding();
        const std::string name = picture.file().filename().string();
        const float end = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - change;
        ImGui::PushTextWrapPos(end);
        ImGui::TextUnformatted(name.c_str());
        ImGui::PopTextWrapPos();
        kit::sameLineRight(change - ImGui::GetStyle().ItemSpacing.x);
        if (kit::button("Change...")) {
            ask(picture.id);
        }
        if (const auto drawn = picture.picture()) {
            kit::textRow("Its size", fmt::format("{} x {}", drawn->fileWidth, drawn->fileHeight));
            for (const std::string& note : drawn->notes) {
                kit::cardNote(kit::Tone::Muted, note);
            }
        } else {
            kit::cardNote(kit::Tone::Warning, "Not shown: " + picture.problem());
        }
        keyed(engine, "Size", picture.parameterPath("size"), [&] { kit::slider("##size", &picture.size, 0.0f, 2.0f, "%.3f", 0, {0.0f, 8.0f}); },
              "Part of the picture's height");
    }
    kit::endCard();
    if (kit::beginCard({.id = "Look", .title = "Look", .state = {.text = fmt::format("{:.0f}%", picture.opacity * 100.0f)}, .startsOpen = false})) {
        keyed(engine, "Tint", picture.parameterPath("color"), [&] { kit::colour("##tint", &picture.color.x); });
        keyed(engine, "Opacity", picture.parameterPath("opacity"), [&] { kit::slider("##opacity", &picture.opacity, 0.0f, 1.0f, "%.2f"); });
    }
    kit::endCard();
}

void CompositionPanel::drawTextInspector(app::Engine& engine, comp::TextLayer& text) {
    if (kit::beginCard({.id = "Text", .title = "Text"})) {
        drawName(text);
        (void)kit::fieldRow("Words");
        if (ImGui::InputTextMultiline("##text", textBuffer_, sizeof(textBuffer_),
                                      ImVec2(ImGui::CalcItemWidth(), ImGui::GetTextLineHeight() * 2.0f + ImGui::GetStyle().FramePadding.y * 2.0f))) {
            text.setText(textBuffer_);
        } else if (!ImGui::IsItemActive() && text.text() != textBuffer_) {
            copyInto(textBuffer_, sizeof(textBuffer_), text.text()); // ADR-3393: or changed its words
        }
        drawFontPicker(text);
        keyed(engine, "Size", text.parameterPath("size"), [&] { kit::slider("##size", &text.size, 0.001f, 0.5f, "%.3f", 0, {0.001f, 4.0f}); },
              "Part of the picture's height");
        static constexpr kit::Segment kAligns[] = {{.label = "Left"}, {.label = "Center"}, {.label = "Right"}};
        (void)kit::fieldRow("Align");
        if (const int to = kit::segmented("##align", kAligns, 3, static_cast<int>(text.align())); to >= 0) {
            text.setAlign(static_cast<comp::TextAlign>(to));
        }
        float tracking = text.tracking();
        if (kit::sliderRow("Spacing", &tracking, -0.3f, 1.0f, "%.3f", "Between letters, as a part of their size")) {
            text.setTracking(tracking);
        }
        float spacing = text.lineSpacing();
        if (kit::sliderRow("Lines", &spacing, 0.2f, 4.0f, "%.2f", "From one line to the next")) {
            text.setLineSpacing(spacing);
        }
    }
    kit::endCard();

    if (kit::beginCard({.id = "Look", .title = "Look", .state = {.text = fmt::format("{:.0f}%", text.opacity * 100.0f)}, .startsOpen = false})) {
        constexpr float kMost = comp::GlyphAtlas::kSpreadEm;
        keyed(engine, "Color", text.parameterPath("color"), [&] { kit::colour("##colour", &text.color.x); });
        keyed(engine, "Opacity", text.parameterPath("opacity"), [&] { kit::slider("##opacity", &text.opacity, 0.0f, 1.0f, "%.2f"); });
        keyed(engine, "Outline", text.parameterPath("outlineWidth"), [&] { withColour("##outline", text.outlineWidth, kMost, "##outlinecolour", &text.outlineColor.x); });
        keyed(engine, "Glow", text.parameterPath("glow"), [&] { withColour("##glow", text.glowRadius, kMost, "##glowcolour", &text.glowColor.x); });
        keyed(engine, "Shadow", text.parameterPath("shadowOpacity"), [&] { kit::slider("##shadow", &text.shadowOpacity, 0.0f, 1.0f, "%.2f"); });
        keyed(engine, "Shadow at", text.parameterPath("shadowOffset"), [&] { kit::numbers("##shadowoffset", &text.shadowOffset.x, 2, -kMost, kMost, "%.4f", 0.0005f); },
              "How far from the letters, as a part of their size");
    }
    kit::endCard();
}

// A width and, after it, the square of its colour.
void CompositionPanel::withColour(const char* id, float& value, float most, const char* colourId, float* rgba) {
    const float square = ImGui::GetFrameHeight();
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    ImGui::SetNextItemWidth(std::max(40.0f, ImGui::CalcItemWidth() - square - gap));
    kit::slider(id, &value, 0.0f, most, "%.4f");
    ImGui::SameLine(0.0f, gap);
    ImGui::ColorEdit4(colourId, rgba, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_Float);
}

void CompositionPanel::drawShapeInspector(app::Engine& engine, comp::ShapeLayer& shape) {
    if (kit::beginCard({.id = "Shape", .title = "Shape"})) {
        drawName(shape);
        static constexpr kit::Segment kShapes[] = {{.label = "Rectangle"}, {.label = "Ellipse"}, {.label = "Line"}};
        (void)kit::fieldRow("Shape");
        if (const int to = kit::segmented("##shape", kShapes, 3, static_cast<int>(shape.shape), 3); to >= 0) {
            shape.shape = static_cast<comp::ShapeKind>(to);
        }
        keyed(engine, "Size", shape.parameterPath("size"), [&] { kit::numbers("##size", &shape.size.x, 2, 0.0f, 8.0f, "%.3f", 0.002f); },
              "Parts of the picture's height");
        keyed(engine, "Corners", shape.parameterPath("cornerRadius"), [&] { kit::slider("##corner", &shape.cornerRadius, 0.0f, 0.5f, "%.3f", 0, {0.0f, 4.0f}); });
    }
    kit::endCard();
    if (kit::beginCard({.id = "Look", .title = "Look", .state = {.text = fmt::format("{:.0f}%", shape.opacity * 100.0f)}, .startsOpen = false})) {
        keyed(engine, "Fill", shape.parameterPath("color"), [&] { kit::colour("##fill", &shape.color.x); });
        keyed(engine, "Opacity", shape.parameterPath("opacity"), [&] { kit::slider("##opacity", &shape.opacity, 0.0f, 1.0f, "%.2f"); });
        keyed(engine, "Outline", shape.parameterPath("strokeWidth"), [&] { withColour("##stroke", shape.strokeWidth, 1.0f, "##strokecolour", &shape.strokeColor.x); });
        keyed(engine, "Glow", shape.parameterPath("glow"), [&] { withColour("##glow", shape.glowRadius, 1.0f, "##glowcolour", &shape.glowColor.x); });
    }
    kit::endCard();
}

void CompositionPanel::drawFontPicker(comp::TextLayer& text) {
    comp::FontDesc font = text.font();
    (void)kit::fieldRow("Font");
    if (kit::beginCombo("##font", font.family)) {
        // A machine has hundreds of families. A filter at the top of the list is the difference
        // between picking a font and scrolling for one.
        (void)kit::searchBox("##fontfilter", "Find a font", fontFilter_, sizeof(fontFilter_));
        const auto lower = [](std::string s) {
            std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        };
        const std::string needle = lower(fontFilter_);
        for (const std::string& family : comp::fontBackend().families()) {
            if (!needle.empty() && lower(family).find(needle) == std::string::npos) {
                continue;
            }
            if (ImGui::Selectable(family.c_str(), family == font.family)) {
                font.family = family;
                font.postScriptName.clear(); // the family plus the traits picks the face
                text.setFont(font);
            }
        }
        ImGui::EndCombo();
    }
    const comp::FontResolution& resolved = text.resolvedFont();
    const std::string& face = resolved.postScriptName; // the system font's starts with a dot
    if (!resolved.available) {
        kit::cardNote(kit::Tone::Warning, fmt::format("{} can't be drawn: no usable face.", text.font().family));
    } else if (resolved.substituted) {
        kit::cardNote(kit::Tone::Warning, fmt::format("{} is not installed. Drawn with {}.", text.font().family, face));
    } else {
        kit::rowTip(face.c_str() + (face.starts_with('.') ? 1 : 0));
    }
    float weight = font.weight;
    if (kit::sliderRow("Weight", &weight, -1.0f, 1.0f, "%.2f", "From light to heavy, as far as the font has it")) {
        font.weight = weight;
        font.postScriptName.clear();
        text.setFont(font);
    }
    bool italic = font.italic;
    if (kit::checkRow("Italic", &italic)) {
        font.italic = italic;
        font.postScriptName.clear();
        text.setFont(font);
    }
}

} // namespace avgen::ui
