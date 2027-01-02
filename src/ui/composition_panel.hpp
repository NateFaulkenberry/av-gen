#pragma once

// The Composition panel (ADR-083): the layer stack, and an inspector for the selected layer.
//
// The authoring loop this exists to make fast: Add Text, type the words, drag it where you want
// it, pick a font, move the playhead, press the key mark, move the playhead, change the value,
// press it again, play. No dialogs, no modes, no Apply button.
//
// Every animatable row carries a key mark at its end. It records a key for that parameter at the
// playhead on the engine's own timeline -- the same timeline the camera and the scene are on --
// and it is lit when the parameter is already automated, so "is this animated?" is answerable by
// looking rather than by opening the timeline.

#include "app/engine.hpp"
#include "rendering/composition_renderer.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>

namespace avgen::ui {

class CompositionPanel {
public:
    // Live statistics from the compositor, for the line along the foot. Optional.
    const rendering::CompositionStats* stats = nullptr;

    // Asks the person for a picture file and hands over the one they choose. Set by the application.
    std::function<void(std::function<void(std::string)>)> choosePicture;

    void draw(app::Engine& engine);

    [[nodiscard]] std::uint32_t selected() const { return selected_; }
    void select(std::uint32_t id) { selected_ = id; }

private:
    void drawToolbar(app::Engine& engine);
    void drawList(app::Engine& engine);
    void drawInspector(app::Engine& engine, comp::Layer& layer);
    void drawTextInspector(app::Engine& engine, comp::TextLayer& text);
    void drawShapeInspector(app::Engine& engine, comp::ShapeLayer& shape);
    void drawPictureInspector(app::Engine& engine, comp::PictureLayer& picture);
    void drawFontPicker(comp::TextLayer& text);
    void drawName(comp::Layer& layer);
    template <typename Draw>
    void keyed(app::Engine& engine, const char* label, const std::string& path, const Draw& draw, const char* tip = nullptr);
    static void withColour(const char* id, float& value, float most, const char* colourId, float* rgba);

    // A file the person chose, waiting for the next frame: 0 makes a layer, else the layer that takes it.
    std::shared_ptr<std::pair<std::uint32_t, std::string>> chosen_;
    void ask(std::uint32_t layer);
    void takeChosen(app::Engine& engine);
    std::string pictureError_;

    std::uint32_t selected_ = 0;
    std::uint32_t bufferOwner_ = 0; // which layer textBuffer_ currently holds
    char textBuffer_[1024] = "";
    char nameBuffer_[96] = "";
    char fontFilter_[64] = "";
};

} // namespace avgen::ui
