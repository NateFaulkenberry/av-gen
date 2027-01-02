#pragma once

// ADR-3359: the live tempo and the player's beat, one row wherever they are offered (Show setup's live settings and
// Perform): the tempo, where it comes from, Tap and "Beat 1 now". Always drawn; disabled when it cannot act -- all of it
// when the tempo is not live, the tempo and Tap while a MIDI clock drives.

#include "app/engine.hpp"
#include "ui/transport_bar.hpp"

#include <cstdint>
#include <functional>
#include <string>

namespace avgen::ui {

// Where each control was last drawn.
struct LiveTempoRects {
    TransportBar::FieldRect tempo, tap, beatOne;
};

// A labelled row of a card whose heading says where it comes from. Wide, in Perform: the number takes the rest of the row,
// and the buttons are a page's.
enum class LiveTempoLook : std::uint8_t { Card, Wide };
void drawLiveTempo(app::Engine& engine, LiveTempoRects* rects = nullptr, LiveTempoLook look = LiveTempoLook::Card);

// Where the tempo comes from now: "From the song", "From MIDI clock", "Set here".
[[nodiscard]] const char* liveTempoFrom(const app::Engine& engine);

struct TempoSourceRects {
    TransportBar::FieldRect source, transport; // the file's source combo, the Start/Stop box
};

// The Modulation tab's tempo lines: what drives the tempo (live, nothing to choose; with a file, the project's choice),
// and whether MIDI Start and Stop play the project.
void drawTempoSource(app::Engine& engine, std::uint64_t clockMessages, TempoSourceRects* rects = nullptr);

// Whose MIDI clock is followed: this machine's choice. `changed` is called with the device's id ("" for automatic).
void drawClockDevice(app::Engine& engine, const std::function<void(const std::string&)>& changed,
                     TransportBar::FieldRect* rect = nullptr);

} // namespace avgen::ui
