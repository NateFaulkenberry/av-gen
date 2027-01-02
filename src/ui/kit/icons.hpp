#pragma once

// The Lucide icons Studio uses (ADR-2291), by name, as UTF-8 strings for ImGui text. The font is merged into the UI
// faces (ui/kit/fonts.cpp), so `ImGui::Text("%s Save", icon::kSave)` draws both. Only these are ever rasterised:
// ImGui 1.92 builds glyphs on demand. Codepoints from Lucide 0.460.0's font build (lucide-font/info.json).
//
// ONE table: every icon is a row of AVGEN_KIT_ICONS, which makes its constant and its entry in `kAll`. The atlas
// test (tests/rendering/test_ui_icon_glyphs.cpp) walks `kAll`, so an icon added here is checked automatically: it
// must resolve to the Lucide source in every interface face, never to a text face's own glyph at that codepoint.
// Inter carries its own glyphs in the Private Use Area (alternate letterforms), which is why the text faces exclude
// the icon range (`kRangeFirst`..`kRangeLast`) when the fonts are built.

#include <array>
#include <cstdint>
#include <string_view>

namespace avgen::ui::kit::icon {

// The Unicode Private Use Area, where every Lucide glyph sits; the text faces exclude it.
inline constexpr std::uint32_t kRangeFirst = 0xE000;
inline constexpr std::uint32_t kRangeLast = 0xF8FF;

// X(constant, UTF-8, codepoint, Lucide name)
#define AVGEN_KIT_ICONS(X) \
    X(kHome, "\xee\x83\xb8", 0xE0F8, "house") \
    X(kOverview, "\xee\x87\x81", 0xE1C1, "layout-dashboard") \
    X(kCreate, "\xee\x90\x97", 0xE417, "sparkles") \
    X(kInspect, "\xee\x94\xbc", 0xE53C, "scan-search") \
    X(kEdit, "\xee\x87\xb9", 0xE1F9, "pencil") \
    X(kRender, "\xee\x8a\x9b", 0xE29B, "clapperboard") \
    X(kAdvanced, "\xee\x86\xb1", 0xE1B1, "wrench") \
    X(kPerform, "\xee\x85\x86", 0xE146, "radio") \
    X(kSearch, "\xee\x85\x95", 0xE155, "search") \
    X(kBell, "\xee\x81\x9d", 0xE05D, "bell") \
    X(kBellDot, "\xee\x90\xb0", 0xE430, "bell-dot") \
    X(kGpu, "\xee\x82\xad", 0xE0AD, "cpu") \
    X(kLock, "\xee\x84\x8f", 0xE10F, "lock") \
    X(kJobs, "\xee\x87\x90", 0xE1D0, "list-checks") \
    X(kAgent, "\xee\x86\xbb", 0xE1BB, "bot") \
    X(kWarning, "\xee\x86\x93", 0xE193, "triangle-alert") \
    X(kError, "\xee\x81\xbb", 0xE07B, "circle-alert") \
    X(kInfo, "\xee\x83\xbe", 0xE0FE, "info") \
    X(kCheck, "\xee\x81\xb0", 0xE070, "check") \
    X(kClose, "\xee\x86\xb2", 0xE1B2, "x") \
    X(kBusy, "\xee\x84\x8e", 0xE10E, "loader-circle") \
    X(kFolderOpen, "\xee\x89\x87", 0xE247, "folder-open") \
    X(kSave, "\xee\x85\x91", 0xE151, "save") \
    X(kUndo, "\xee\x8a\xa1", 0xE2A1, "undo-2") \
    X(kSwap, "\xee\x89\x8a", 0xE24A, "arrow-left-right") \
    X(kRedo, "\xee\x8a\xa0", 0xE2A0, "redo-2") \
    X(kGauge, "\xee\x86\xbf", 0xE1BF, "gauge") \
    X(kCommand, "\xee\x82\x9e", 0xE09E, "command") \
    X(kDot, "\xee\x8d\x89", 0xE349, "circle-dot") \
    X(kHeld, "\xee\x8a\x96", 0xE296, "hourglass") \
    X(kExternal, "\xee\x84\x8a", 0xE10A, "link-2-off") \
    X(kSuccess, "\xee\x88\xa6", 0xE226, "circle-check") \
    X(kFailed, "\xee\x82\x88", 0xE088, "circle-x") \
    X(kKeyboard, "\xee\x8a\x84", 0xE284, "keyboard") \
    X(kChevronDown, "\xee\x81\xb1", 0xE071, "chevron-down") \
    X(kReset, "\xee\x85\x8c", 0xE14C, "rotate-ccw") \
    X(kRoute, "\xee\x95\x83", 0xE543, "route") \
    X(kMidi, "\xee\x95\xa6", 0xE566, "piano") \
    X(kSelect, "\xee\x87\x9b", 0xE1DB, "locate-fixed") \
    X(kCollapseAll, "\xee\x88\xa8", 0xE228, "chevrons-down-up") \
    X(kChevronRight, "\xee\x81\xb3", 0xE073, "chevron-right") \
    X(kUp, "\xee\x81\x8e", 0xE04E, "arrow-up") \
    X(kDown, "\xee\x81\x86", 0xE046, "arrow-down") \
    X(kAttach, "\xee\x84\xb1", 0xE131, "paperclip") \
    X(kPlay, "\xee\x85\x80", 0xE140, "play") \
    X(kTrash, "\xee\x86\x8e", 0xE18E, "trash-2") \
    X(kProjector, "\xee\x92\xb4", 0xE4B4, "projector") \
    X(kRecord, "\xee\x81\xba", 0xE07A, "circle") \
    X(kStop, "\xee\x85\xab", 0xE16B, "square") \
    X(kPause, "\xee\x84\xb2", 0xE132, "pause") \
    X(kStepBack, "\xee\x8f\xad", 0xE3ED, "step-back") \
    X(kStepForward, "\xee\x8f\xae", 0xE3EE, "step-forward") \
    X(kSound, "\xee\x86\xab", 0xE1AB, "volume-2") \
    X(kSoundOff, "\xee\x86\xac", 0xE1AC, "volume-x") \
    X(kTimeNote, "\xee\x90\x91", 0xE411, "message-square-plus") \
    X(kPerson, "\xee\x86\x9f", 0xE19F, "user") \
    X(kDetails, "\xee\x90\xb6", 0xE436, "panel-right") \
    X(kMore, "\xee\x82\xba", 0xE0BA, "ellipsis") \
    X(kAsk, "\xee\x87\x97", 0xE1D7, "hand") \
    X(kSnap, "\xee\x8a\xb5", 0xE2B5, "magnet") \
    X(kUse, "\xee\x81\x8f", 0xE04F, "arrow-up-left") \
    X(kFile, "\xee\x83\x84", 0xE0C4, "file") \
    X(kSliders, "\xee\x8a\x9a", 0xE29A, "sliders-horizontal") \
    X(kPeople, "\xee\x86\xa4", 0xE1A4, "users") \
    X(kFolder, "\xee\x83\x9c", 0xE0DC, "folder") \
    X(kMonitor, "\xee\x84\xa1", 0xE121, "monitor") \
    X(kBox, "\xee\x81\xa5", 0xE065, "box") \
    X(kVideo, "\xee\x86\xa5", 0xE1A5, "video") \
    X(kPrivacy, "\xee\x87\xbf", 0xE1FF, "shield-check") \
    X(kWeb, "\xee\x82\xbd", 0xE0BD, "external-link") \
    X(kShown, "\xee\x82\xbe", 0xE0BE, "eye") \
    X(kHidden, "\xee\x82\xbf", 0xE0BF, "eye-off") \
    X(kUnlocked, "\xee\x84\x90", 0xE110, "lock-open") \
    X(kStar, "\xee\x85\xba", 0xE17A, "star") \
    X(kCopy, "\xee\x82\xa2", 0xE0A2, "copy") \
    X(kForward, "\xee\x81\x8d", 0xE04D, "arrow-right") \
    X(kBack, "\xee\x81\x8c", 0xE04C, "arrow-left") \
    X(kList, "\xee\x84\x8c", 0xE10C, "list") \
    X(kHelp, "\xee\x82\x82", 0xE082, "circle-help") \
    X(kGrip, "\xee\x83\xae", 0xE0EE, "grip-vertical") \
    X(kText, "\xee\x86\x98", 0xE198, "type") \
    X(kImage, "\xee\x83\xb9", 0xE0F9, "image") \
    X(kLight, "\xee\x87\x82", 0xE1C2, "lightbulb") \
    X(kAgain, "\xee\x85\x89", 0xE149, "refresh-cw") \
    X(kAdd, "\xee\x85\x81", 0xE141, "plus") \
    X(kCamera, "\xee\x81\xa8", 0xE068, "camera") \
    X(kMusic, "\xee\x84\xa6", 0xE126, "music") \
    X(kMove, "\xee\x84\xa5", 0xE125, "move") \
    X(kTurn, "\xee\x8b\xaa", 0xE2EA, "rotate-3d") \
    X(kScale, "\xee\x8b\xac", 0xE2EC, "scaling") \
    X(kFrame, "\xee\x8a\x9e", 0xE29E, "focus") \
    X(kFill, "\xee\x84\x96", 0xE116, "maximize") \
    X(kLayers, "\xee\x84\x84", 0xE104, "layers") \
    X(kLoop, "\xee\x85\x8a", 0xE14A, "repeat") \
    X(kToStart, "\xee\x85\xa3", 0xE163, "skip-back") \
    X(kToEnd, "\xee\x85\xa4", 0xE164, "skip-forward") \
    X(kRewind, "\xee\x85\x8b", 0xE14B, "rewind") \
    X(kFastForward, "\xee\x83\x81", 0xE0C1, "fast-forward") \
    X(kExpandAll, "\xee\x88\x91", 0xE211, "chevrons-up-down") \
    X(kWide, "\xee\x87\x86", 0xE1C6, "move-horizontal") \
    X(kTall, "\xee\x87\x87", 0xE1C7, "move-vertical") \
    X(kNoPicture, "\xee\x87\x80", 0xE1C0, "image-off") \
    X(kClock, "\xee\x89\x90", 0xE250, "clock-3") \
    X(kQueueAdd, "\xee\x88\xbf", 0xE23F, "list-plus")

#define AVGEN_KIT_ICON_CONSTANT(name, utf8, codepoint, lucide) inline constexpr const char* name = utf8;
AVGEN_KIT_ICONS(AVGEN_KIT_ICON_CONSTANT)
#undef AVGEN_KIT_ICON_CONSTANT

struct IconEntry {
    std::string_view name;   // the constant, "kSave"
    std::string_view utf8;
    std::uint32_t codepoint;
    std::string_view lucide; // Lucide's own name, "save"
};

#define AVGEN_KIT_ICON_ENTRY(name, utf8, codepoint, lucide) IconEntry{#name, utf8, codepoint, lucide},
inline constexpr std::array kAll = {AVGEN_KIT_ICONS(AVGEN_KIT_ICON_ENTRY)};
#undef AVGEN_KIT_ICON_ENTRY

} // namespace avgen::ui::kit::icon
