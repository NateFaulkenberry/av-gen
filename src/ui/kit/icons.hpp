#pragma once

// The Lucide icons Studio uses (ADR-2291), by name, as UTF-8 strings for ImGui text. The font is merged into the UI
// face (ui/kit/fonts.cpp), so `ImGui::Text("%s Save", icon::kSave)` draws both. Only these are ever rasterised: ImGui
// 1.92 builds glyphs on demand. Codepoints from Lucide 0.460.0's font build (lucide-font/info.json).

namespace avgen::ui::kit::icon {

inline constexpr const char* kHome = "\xee\x83\xb8";          // house           U+E0F8
inline constexpr const char* kOverview = "\xee\x87\x81";      // layout-dashboard U+E1C1
inline constexpr const char* kCreate = "\xee\x90\x97";        // sparkles        U+E417
inline constexpr const char* kInspect = "\xee\x94\xbc";       // scan-search     U+E53C
inline constexpr const char* kEdit = "\xee\x87\xb9";          // pencil          U+E1F9
inline constexpr const char* kRender = "\xee\x8a\x9b";        // clapperboard    U+E29B
inline constexpr const char* kAdvanced = "\xee\x86\xb1";      // wrench          U+E1B1
inline constexpr const char* kPerform = "\xee\x85\x86";       // radio           U+E146
inline constexpr const char* kSearch = "\xee\x85\x95";        // search          U+E155
inline constexpr const char* kBell = "\xee\x81\x9d";          // bell            U+E05D
inline constexpr const char* kBellDot = "\xee\x90\xb0";       // bell-dot        U+E430
inline constexpr const char* kGpu = "\xee\x82\xad";           // cpu             U+E0AD
inline constexpr const char* kLock = "\xee\x84\x8f";          // lock            U+E10F
inline constexpr const char* kJobs = "\xee\x87\x90";          // list-checks     U+E1D0
inline constexpr const char* kAgent = "\xee\x86\xbb";         // bot             U+E1BB
inline constexpr const char* kWarning = "\xee\x86\x93";       // triangle-alert  U+E193
inline constexpr const char* kError = "\xee\x81\xbb";         // circle-alert    U+E07B
inline constexpr const char* kInfo = "\xee\x83\xbe";          // info            U+E0FE
inline constexpr const char* kCheck = "\xee\x81\xb0";         // check           U+E070
inline constexpr const char* kClose = "\xee\x86\xb2";         // x               U+E1B2
inline constexpr const char* kBusy = "\xee\x84\x8e";          // loader-circle   U+E10E
inline constexpr const char* kFolderOpen = "\xee\x89\x87";    // folder-open     U+E247
inline constexpr const char* kSave = "\xee\x85\x91";          // save            U+E151
inline constexpr const char* kUndo = "\xee\x8a\xa1";          // undo-2          U+E2A1
inline constexpr const char* kRedo = "\xee\x8a\xa0";          // redo-2          U+E2A0
inline constexpr const char* kGauge = "\xee\x86\xbf";         // gauge           U+E1BF
inline constexpr const char* kCommand = "\xee\x82\x9e";       // command         U+E09E
inline constexpr const char* kDot = "\xee\x8d\x89";           // circle-dot      U+E349
inline constexpr const char* kHeld = "\xee\x8a\x96";          // hourglass       U+E296
inline constexpr const char* kExternal = "\xee\x84\x8a";      // link-2-off      U+E10A
inline constexpr const char* kSuccess = "\xee\x88\xa6";       // circle-check    U+E226
inline constexpr const char* kFailed = "\xee\x82\x88";        // circle-x        U+E088
inline constexpr const char* kKeyboard = "\xee\x8a\x84";      // keyboard        U+E284
inline constexpr const char* kChevronDown = "\xee\x81\xb1";   // chevron-down    U+E071

} // namespace avgen::ui::kit::icon
