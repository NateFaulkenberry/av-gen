#include "ui/theme.hpp"

#include "ui/kit/tokens.hpp"

#include <SDL3/SDL.h>

#include <array>
#include <string>

namespace avgen::ui {

ResolvedTheme resolveTheme(app::AppearanceTheme preference) {
    if (preference == app::AppearanceTheme::Light) {
        return ResolvedTheme::Light;
    }
    if (preference == app::AppearanceTheme::Dark) {
        return ResolvedTheme::Dark;
    }
    return SDL_GetSystemTheme() == SDL_SYSTEM_THEME_LIGHT ? ResolvedTheme::Light : ResolvedTheme::Dark;
}

const char* appearanceThemeName(app::AppearanceTheme theme) {
    switch (theme) {
    case app::AppearanceTheme::System: return "System";
    case app::AppearanceTheme::Dark: return "Dark";
    case app::AppearanceTheme::Light: return "Light";
    }
    return "System";
}

bool appearanceThemeFromName(const std::string& name, app::AppearanceTheme& out) {
    for (const auto theme : {app::AppearanceTheme::System, app::AppearanceTheme::Dark,
                             app::AppearanceTheme::Light}) {
        if (name == ui::appearanceThemeName(theme)) {
            out = theme;
            return true;
        }
    }
    return false;
}

namespace {

ImU32 col(kit::Rgba c) { return IM_COL32(c.r, c.g, c.b, c.a); }

// The colour values live in ui/kit/tokens.cpp (ADR-2291), where the CPU suite checks their contrast. The dark palette is
// the one this application is designed in; the light one is derived by role, not by inverting numbers.
Palette paletteFrom(const kit::PaletteTokens& t) {
    Palette p;
    p.ground = col(t.ground);
    p.panel = col(t.panel);
    p.lane = col(t.lane);
    p.raised = col(t.raised);
    p.control = col(t.control);
    p.border = col(t.border);
    p.borderStrong = col(t.borderStrong);
    p.text = col(t.text);
    p.textMuted = col(t.textMuted);
    p.textDisabled = col(t.textDisabled);
    p.hover = col(t.hover);
    p.selected = col(t.selected);
    p.active = col(t.active);
    p.playing = col(t.playing);
    p.primary = col(t.primary);
    p.onPrimary = col(t.onPrimary);
    p.bar = col(t.bar);
    p.topBar = col(t.topBar);
    p.performBar = col(t.performBar);
    p.card = col(t.card);
    p.line = col(t.line);
    p.menuLine = col(t.menuLine);
    p.barLine = col(t.barLine);
    p.track = col(t.track);
    p.scroll = col(t.scroll);
    p.dialog = col(t.dialog);
    p.dialogCard = col(t.dialogCard);
    p.picked = col(t.picked);
    p.onPicked = col(t.onPicked);
    p.danger = col(t.danger);
    p.accent = col(t.accent);
    p.accentMuted = col(t.accentMuted);
    p.processing = col(t.processing);
    p.warning = col(t.warning);
    p.error = col(t.error);
    p.success = col(t.success);
    // Warm, because everything else on the strip is cool: the playhead has to be findable without looking for it.
    p.playhead = col(t.playhead);
    p.live = col(t.live);
    p.draft = col(t.draft);
    p.agent = col(t.agent);
    p.agentFill = col(t.agentFill);
    p.art = col(t.art);
    p.dirty = col(t.dirty);
    p.held = col(t.held);
    p.waiting = col(t.waiting);
    p.focus = col(t.focus);
    p.pen = col(t.pen);
    p.penOutline = col(t.penOutline);
    return p;
}

Palette darkPalette() { return paletteFrom(kit::darkTokens()); }
Palette lightPalette() { return paletteFrom(kit::lightTokens()); }

Palette g_palette = darkPalette();

} // namespace

const Palette& palette() { return g_palette; }

OverPicture::OverPicture() : was_(g_palette) { g_palette = darkPalette(); }
OverPicture::~OverPicture() { g_palette = was_; }

void applyTheme(app::AppearanceTheme preference) {
    ImGuiStyle& style = ImGui::GetStyle();
    const bool light = resolveTheme(preference) == ResolvedTheme::Light;
    g_palette = light ? lightPalette() : darkPalette();
    ImGui::StyleColorsDark(&style);
    if (light) {
        ImGui::StyleColorsLight(&style);
    }

    // ADR-2291: the metrics are the tokens' (24 pt controls, 28 pt rows, square panels, 4 pt frames, 6 pt popups).
    const kit::Metrics& m = kit::metrics();
    style.FontSizeBase = m.fontUi;
    style.WindowPadding = ImVec2(m.windowPadX, m.windowPadY);
    style.FramePadding = ImVec2(m.framePadX, m.framePadY);
    style.ItemSpacing = ImVec2(m.itemSpacingX, m.itemSpacingY);
    style.ItemInnerSpacing = ImVec2(m.itemInnerX, m.itemInnerY);
    style.CellPadding = ImVec2(4.0f, 2.0f);
    style.WindowRounding = m.radiusPanel;
    style.ChildRounding = m.radiusPanel;
    style.FrameRounding = m.radiusFrame;
    style.PopupRounding = m.radiusPopup;
    style.ScrollbarRounding = m.radiusFrame;
    style.GrabRounding = m.radiusFrame;
    style.TabRounding = m.radiusFrame;
    style.WindowBorderSize = 1.0f;
    style.ChildBorderSize = 1.0f;
    style.FrameBorderSize = 1.0f; // a control must be findable against its panel (the checkbox finding)
    style.PopupBorderSize = 1.0f;
    style.ScrollbarSize = m.scrollbar;
    style.GrabMinSize = 8.0f;

    // ---- the affordances a pointer has to be able to find (the brief's section 15) -------------
    //
    // A divider a person can see and cannot grab is worse than no divider: it advertises a
    // resize and then refuses one. These are the two numbers that decide whether a panel edge is
    // reachable, and both were at Dear ImGui's defaults, which are sized for a demo window rather
    // than for a docked editor somebody rearranges all day.
    //
    // `DockingSeparatorSize` is what is *drawn* between two docked panels, and
    // `WindowBorderHoverPadding` is how far either side of a border still counts as being on it --
    // the second is the one that actually matters, because it is the hit target rather than the
    // picture of one. Four and a half points of reach around a one-point line is a ten-point target, which is
    // comfortable without making the border ambiguous with the first widget inside the panel.
    style.DockingSeparatorSize = 1.0f;
    style.WindowBorderHoverPadding = 4.5f;
    // Slightly generous around every other widget too. ImGui's own note warns against growing this
    // far, because overlapping widgets resolve to whichever was submitted first -- one point is
    // below the size of any gap in this UI, so nothing can overlap that did not already.
    style.TouchExtraPadding = ImVec2(1.0f, 1.0f);

    // ---- menus and popups (the addendum's section 8) ------------------------------------------
    //
    // Context menus are the one surface a person reads under time pressure, so they get more room
    // per row than a panel does and a tighter gap between rows, which is what makes a list scan as
    // a list rather than as a column of buttons.
    style.WindowMenuButtonPosition = ImGuiDir_None;
    // A disabled item has to read as *present but unavailable*, not as absent. ImGui's default
    // multiplies alpha by 0.6, which on this dark palette leaves a grey close enough to the
    // enabled text that the difference is only visible side by side.
    style.DisabledAlpha = 0.42f;
    style.SeparatorTextBorderSize = 1.0f;
    style.TabBarOverlineSize = 2.0f;

    ImVec4* c = style.Colors;
    const Palette& p = g_palette;
    const auto v = [](ImU32 col) { return ImGui::ColorConvertU32ToFloat4(col); };
    // Opaque where a window background must hide what is behind it, and alpha-carrying where the
    // role is a wash. Taking the alpha from the palette everywhere would make a translucent
    // dockspace, which on this renderer shows the previous frame through the chrome.
    const auto solid = [&v](ImU32 col) {
        ImVec4 out = v(col);
        out.w = 1.0f;
        return out;
    };

    c[ImGuiCol_WindowBg] = solid(p.panel);
    c[ImGuiCol_ChildBg] = solid(p.lane);
    c[ImGuiCol_PopupBg] = solid(p.raised);
    c[ImGuiCol_ModalWindowDimBg] = v(p.penOutline); // the page behind a dialog, darker in both themes
    c[ImGuiCol_ModalWindowDimBg].w = 0.5f;
    c[ImGuiCol_Border] = v(p.border);
    c[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_Text] = solid(p.text);
    c[ImGuiCol_TextDisabled] = solid(p.textDisabled);

    c[ImGuiCol_FrameBg] = solid(p.control);
    c[ImGuiCol_FrameBgHovered] = solid(p.hover);
    c[ImGuiCol_FrameBgActive] = solid(p.selected);

    c[ImGuiCol_TitleBg] = solid(p.ground);
    c[ImGuiCol_TitleBgActive] = solid(p.raised);
    c[ImGuiCol_TitleBgCollapsed] = solid(p.ground);
    c[ImGuiCol_MenuBarBg] = solid(p.ground);
    c[ImGuiCol_ScrollbarBg] = solid(p.ground);
    c[ImGuiCol_ScrollbarGrab] = solid(p.scroll);
    c[ImGuiCol_ScrollbarGrabHovered] = solid(p.border);
    c[ImGuiCol_ScrollbarGrabActive] = solid(p.accentMuted);

    // A button is a raised surface that brightens, and only *commits* to the accent while it is
    // held. Before this the accent was the hover colour, so merely sweeping the pointer across a
    // toolbar lit every button in it as though it had been pressed.
    c[ImGuiCol_Button] = solid(p.raised);
    c[ImGuiCol_ButtonHovered] = solid(p.hover);
    c[ImGuiCol_ButtonActive] = solid(p.active);

    c[ImGuiCol_Header] = solid(p.selected);
    c[ImGuiCol_HeaderHovered] = solid(p.hover);
    c[ImGuiCol_HeaderActive] = solid(p.active);

    c[ImGuiCol_Tab] = solid(p.ground);
    c[ImGuiCol_TabHovered] = solid(p.hover);
    c[ImGuiCol_TabSelected] = solid(p.raised);
    c[ImGuiCol_TabDimmed] = solid(p.ground);
    c[ImGuiCol_TabDimmedSelected] = solid(p.card);
    // The one line that says which tab is live. A selected tab differs from its neighbours by a
    // surface that is one step lighter, which is legible and quiet; the accent overline is what
    // makes it unambiguous without shouting.
    c[ImGuiCol_TabSelectedOverline] = solid(p.accent);
    c[ImGuiCol_TabDimmedSelectedOverline] = v(p.accentMuted);

    c[ImGuiCol_CheckMark] = solid(p.accent);
    c[ImGuiCol_SliderGrab] = solid(p.accentMuted);
    c[ImGuiCol_SliderGrabActive] = solid(p.accent);
    c[ImGuiCol_NavCursor] = solid(p.focus);

    c[ImGuiCol_Separator] = v(p.border);
    c[ImGuiCol_SeparatorHovered] = solid(p.accentMuted);
    c[ImGuiCol_SeparatorActive] = solid(p.accent);

    // The dock separators and the window resize grip: the panel-resize affordance (the brief's
    // section 15). They are drawn, not invisible, and they answer the pointer -- a splitter you
    // cannot see is one you have to discover by accident.
    c[ImGuiCol_ResizeGrip] = v(p.border);
    c[ImGuiCol_ResizeGripHovered] = solid(p.accentMuted);
    c[ImGuiCol_ResizeGripActive] = solid(p.accent);
    c[ImGuiCol_DockingPreview] = v(p.accentMuted);
    c[ImGuiCol_DockingEmptyBg] = solid(p.ground);

    c[ImGuiCol_PlotLines] = solid(p.accent);
    c[ImGuiCol_PlotHistogram] = solid(p.accentMuted);
    c[ImGuiCol_TableHeaderBg] = solid(p.ground);
    c[ImGuiCol_TableBorderStrong] = v(p.border);
    c[ImGuiCol_TableBorderLight] = v(p.border);
    c[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt] = v(p.lane);
    c[ImGuiCol_TextSelectedBg] = solid(p.selected);
    c[ImGuiCol_DragDropTarget] = solid(p.accent);
}

} // namespace avgen::ui
