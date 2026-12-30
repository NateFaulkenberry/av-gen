#pragma once

// ADR-3398: the colours that follow the chord, where they are ridden (Perform) and where they are set (the inspector's
// harmony group): the wheel, its twelve colours with the chord's three marked, and how it changes. Always drawn; disabled
// when the project has no harmony.

#include "app/engine.hpp"
#include "ui/transport_bar.hpp"

#include <array>
#include <functional>

namespace avgen::ui {

// Where each control was last drawn.
struct HarmonyRects {
    TransportBar::FieldRect wheel, transition, hold, wheelTransition, lock;
    std::array<TransportBar::FieldRect, 12> notes;
};

// Sets a harmony/* parameter's own value.
using HarmonyWrite = std::function<void(const params::IParameter&, float)>;

// The wheel's name to choose, and its colours.
void drawHarmonyWheel(app::Engine& engine, const HarmonyWrite& write, HarmonyRects* rects = nullptr);
// The wheel, then how long a change of chord and of wheel takes, the least time between two, and the lock.
void drawHarmony(app::Engine& engine, const HarmonyWrite& write, HarmonyRects* rects = nullptr);

} // namespace avgen::ui
