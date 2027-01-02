#include "ui/kit/tokens.hpp"

#include <algorithm>
#include <cmath>

namespace avgen::ui::kit {

namespace {
constexpr Rgba c(int r, int g, int b, int a = 255) {
    return Rgba{static_cast<std::uint8_t>(r), static_cast<std::uint8_t>(g), static_cast<std::uint8_t>(b),
                static_cast<std::uint8_t>(a)};
}
} // namespace

PaletteTokens darkTokens() {
    PaletteTokens p;
    p.ground = c(14, 16, 20);
    p.panel = c(19, 22, 27);
    p.lane = c(24, 28, 35);
    p.raised = c(38, 44, 55);
    p.control = c(46, 53, 66);
    // Raised (A4 4.2): a divider at 1.5:1 was findable only by looking for it.
    p.border = c(70, 78, 94);
    p.borderStrong = c(120, 132, 152, 235);
    p.text = c(230, 234, 242);
    p.textMuted = c(150, 159, 175);
    // Raised from (104, 112, 128), 3.6:1 on a panel and 2.5:1 on a control: a disabled label must read as present.
    p.textDisabled = c(122, 130, 146);
    p.hover = c(52, 60, 74);
    p.selected = c(42, 78, 126);
    p.active = c(56, 104, 168);
    p.playing = c(82, 122, 172, 46);
    p.primary = c(60, 112, 180);
    p.onPrimary = c(255, 255, 255);
    p.bar = c(14, 16, 20);
    p.topBar = c(28, 33, 41); // lighter than the menus over it and the page under it
    p.performBar = p.topBar;
    p.card = c(24, 28, 35);
    p.line = c(38, 44, 55);
    p.divider = c(36, 42, 52);
    p.menuLine = p.divider;
    p.track = c(46, 53, 66);
    p.scroll = p.raised;
    p.dialog = c(25, 29, 37);
    p.dialogCard = c(31, 36, 46);
    p.picked = c(44, 79, 128);
    p.onPicked = c(255, 255, 255);
    p.danger = c(196, 44, 48); // as in the drawings: the red of a running show
    p.accent = c(82, 158, 245);
    p.accentMuted = c(60, 104, 158);
    p.processing = c(92, 164, 236);
    p.warning = c(226, 168, 72);
    p.error = c(226, 96, 88);
    p.success = c(104, 190, 128);
    p.playhead = c(255, 196, 92);
    p.live = c(196, 44, 48);
    p.draft = c(186, 150, 255);
    p.agent = c(180, 138, 232);
    p.agentFill = c(124, 82, 184);
    p.art = c(224, 160, 106);
    p.dirty = c(232, 180, 90);
    p.held = c(160, 150, 200);
    p.waiting = c(150, 165, 190);
    p.focus = c(120, 180, 255);
    p.pen = c(255, 36, 36);
    p.penOutline = c(14, 14, 14);
    return p;
}

PaletteTokens lightTokens() {
    PaletteTokens p;
    p.ground = c(226, 229, 234);
    p.panel = c(240, 242, 245);
    p.lane = c(231, 234, 239);
    p.raised = c(250, 251, 253);
    p.control = c(255, 255, 255);
    p.border = c(150, 158, 171);
    p.borderStrong = c(92, 102, 118, 235);
    p.text = c(24, 28, 36);
    p.textMuted = c(90, 98, 112);
    p.textDisabled = c(120, 127, 140);
    p.hover = c(214, 221, 231);
    p.selected = c(178, 203, 235);
    p.active = c(140, 178, 226);
    p.playing = c(94, 140, 200, 40);
    p.primary = c(30, 106, 200);
    p.onPrimary = c(255, 255, 255);
    p.bar = c(250, 251, 253);
    p.topBar = p.bar;
    p.performBar = p.ground;
    p.card = c(250, 251, 253);
    p.line = c(215, 220, 228);
    p.divider = c(218, 223, 230);
    p.menuLine = c(0, 0, 0, 0);
    p.track = c(215, 220, 228);
    p.scroll = c(178, 185, 197); // a white one would vanish beside the white cards
    p.dialog = c(240, 242, 245);
    p.dialogCard = c(255, 255, 255);
    p.picked = c(219, 232, 250);
    p.onPicked = c(19, 79, 153);
    p.danger = c(184, 40, 44);
    p.accent = c(30, 106, 200);
    p.accentMuted = c(122, 160, 210);
    p.processing = c(38, 116, 208);
    p.warning = c(160, 104, 10);
    p.error = c(184, 54, 48);
    p.success = c(40, 120, 62);
    p.playhead = c(176, 100, 0);
    p.live = c(184, 40, 44);
    p.draft = c(118, 72, 196);
    p.agent = c(122, 70, 184);
    p.agentFill = c(122, 70, 184);
    p.art = c(154, 90, 28);
    p.dirty = c(160, 100, 8);
    p.held = c(100, 88, 150);
    p.waiting = c(88, 100, 124);
    p.focus = c(30, 106, 200);
    p.pen = c(255, 36, 36);
    p.penOutline = c(14, 14, 14);
    return p;
}

double relativeLuminance(Rgba col) {
    const auto lin = [](std::uint8_t v) {
        const double s = v / 255.0;
        return s <= 0.03928 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * lin(col.r) + 0.7152 * lin(col.g) + 0.0722 * lin(col.b);
}

Rgba over(Rgba fg, Rgba bg) {
    const double a = fg.a / 255.0;
    const auto mix = [a](std::uint8_t f, std::uint8_t b) {
        return static_cast<std::uint8_t>(std::lround(f * a + b * (1.0 - a)));
    };
    return Rgba{mix(fg.r, bg.r), mix(fg.g, bg.g), mix(fg.b, bg.b), 255};
}

double contrast(Rgba fg, Rgba bg) {
    bg.a = 255;
    const double l1 = relativeLuminance(over(fg, bg));
    const double l2 = relativeLuminance(bg);
    return (std::max(l1, l2) + 0.05) / (std::min(l1, l2) + 0.05);
}

std::vector<ContrastRule> contrastRules(const PaletteTokens& p) {
    // 7:1 for body text, 4.5:1 for secondary text and text on fills, 3:1 for disabled text and for every colour that
    // carries meaning as a mark (WCAG 1.4.11), 2:1 for a divider that must be findable.
    std::vector<ContrastRule> r = {
        {"text on panel", p.text, p.panel, 7.0},
        {"text on lane", p.text, p.lane, 7.0},
        {"text on control", p.text, p.control, 4.5},
        {"text on raised", p.text, p.raised, 4.5},
        {"text on hover", p.text, p.hover, 4.5},
        {"text on selected", p.text, p.selected, 4.5},
        {"text muted on panel", p.textMuted, p.panel, 4.5},
        {"text muted on lane", p.textMuted, p.lane, 4.5},
        {"text muted on raised", p.textMuted, p.raised, 4.5},
        {"text disabled on panel", p.textDisabled, p.panel, 3.0},
        {"text disabled on control", p.textDisabled, p.control, 3.0},
        {"border on panel", p.border, p.panel, 2.0},
        {"border on ground", p.border, p.ground, 2.0},
        {"white text on the live fill", Rgba{255, 255, 255, 255}, p.live, 4.5},
        {"words on the primary fill", p.onPrimary, p.primary, 4.5},
        {"text on card", p.text, p.card, 7.0},
        {"text muted on card", p.textMuted, p.card, 4.5},
        {"text disabled on card", p.textDisabled, p.card, 3.0},
        {"text on a pop-up", p.text, p.dialog, 7.0},
        {"text on a pop-up's card", p.text, p.dialogCard, 7.0},
        {"text muted on a pop-up's card", p.textMuted, p.dialogCard, 4.5},
        {"text on the top bar", p.text, p.topBar, 7.0},
        {"text muted on the top bar", p.textMuted, p.topBar, 4.5},
        {"text disabled on the top bar", p.textDisabled, p.topBar, 3.0},
        {"unsaved, on the top bar", p.dirty, p.topBar, 3.0},
        {"text muted on Perform's bar", p.textMuted, p.performBar, 4.5},
        {"text muted on a bar over the picture", p.textMuted, p.bar, 4.5},
        {"the top bar beside the menus' row", p.topBar, p.ground, 1.15},
        {"words on the open tab", p.onPicked, p.picked, 4.5},
        {"white words on the danger fill", Rgba{255, 255, 255, 255}, p.danger, 4.5},
        {"white words on the agent's fill", p.onPrimary, p.agentFill, 4.5},
        {"the art agent's name on card", p.art, p.card, 4.5},
        {"the agent's name on card", p.agent, p.card, 4.5},
        {"warning on card", p.warning, p.card, 3.0},
        {"error on card", p.error, p.card, 3.0},
        {"success on card", p.success, p.card, 3.0},
        {"a slider's handle on its track", p.accent, p.track, 3.0},
        {"playhead on lane", p.playhead, p.lane, 3.0},
        {"focus ring on panel", p.focus, p.panel, 3.0},
    };
    // A divider is quiet (the owner, 1 Jan 2027): to be found beside the page, and hardly more than a card's outline. Where
    // two sides have colors of their own, as the light footer and page, those part them and the line need not.
    r.push_back({"a divider on the page", p.divider, p.panel, 1.15});
    if (p.menuLine.a != 0) {
        r.push_back({"the line under the menus, on their row", p.menuLine, p.ground, 1.2});
        r.push_back({"a divider on the footer", p.divider, p.ground, 1.2});
        r.push_back({"the top bar beside the page", p.topBar, p.panel, 1.1});
    } else {
        r.push_back({"a divider on the top bar", p.divider, p.topBar, 1.25});
        r.push_back({"the footer beside the page", p.ground, p.panel, 1.1});
        r.push_back({"the menus' row beside the top bar", p.ground, p.topBar, 1.2});
    }
    for (const auto& [name, role] : {std::pair{"accent", p.accent}, std::pair{"warning", p.warning},
                                     std::pair{"error", p.error}, std::pair{"success", p.success},
                                     std::pair{"draft", p.draft}, std::pair{"agent", p.agent}, std::pair{"art", p.art},
                                     std::pair{"dirty", p.dirty}, std::pair{"held", p.held},
                                     std::pair{"waiting", p.waiting}, std::pair{"live", p.live}}) {
        r.push_back({name, role, p.panel, 3.0});
        r.push_back({name, role, p.ground, 3.0});
    }
    return r;
}

const Metrics& metrics() {
    static const Metrics m;
    return m;
}

} // namespace avgen::ui::kit
