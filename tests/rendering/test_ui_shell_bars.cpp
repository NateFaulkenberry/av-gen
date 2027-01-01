// The top bar and the footer, with REAL ImGui mouse input through StudioShell::draw. No window, no GPU.
// `[.shell-bars-look]` (hidden) draws them into pictures: AVGEN_LOOK_DIR=<folder>.

#include "rendering/imgui_errors.hpp"
#include "rendering/ui_lines.hpp"
#include "rendering/ui_picture.hpp"
#include "ui/e2e/item_registry.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/shell/command_table.hpp"
#include "ui/shell/commands.hpp"
#include "ui/shell/shell.hpp"
#include "ui/studio/store.hpp"
#include "ui/theme.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

using namespace avgen;
using namespace avgen::ui;

namespace {

constexpr const char* kMenus = "##MainMenuBar";
constexpr const char* kTop = "##studio-project-bar";
constexpr const char* kFoot = "##studio-status-bar";

struct Bars {
    ImGuiContext* ctx = ImGui::CreateContext();
    studio::StudioStore store;
    shell::CommandRegistry commands;
    shell::StudioShell shell;
    shell::ShellHost host;
    shell::FrameFacts facts;
    testui::Picture look;
    int performs = 0;

    explicit Bars(ImVec2 size, app::AppearanceTheme theme = app::AppearanceTheme::Dark) {
        testui::failOnImGuiErrors();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = size;
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        applyTheme(theme);
        REQUIRE(kit::loadFonts());
        shell::Command perform;
        perform.id = shell::cmd::kPerform;
        perform.label = "Perform";
        perform.category = "View";
        perform.run = [this] { ++performs; };
        REQUIRE(commands.add(std::move(perform)).has_value());
        ui::session::SessionInfoView v;
        v.project.state = "open";
        v.project.file = "/tmp/Tide Garden.avgen/project.json";
        v.project.folder = "/tmp/Tide Garden.avgen";
        v.project.writable = true;
        v.revisions = {41, 40, 41, true};
        v.apiLevel = 3;
        (void)store.applyInfo(v);
        host.store = &store;
        host.commands = &commands;
        host.accountMenu.shown = true;
        host.accountMenu.label = "Studio";
        host.accountMenu.state = "Signed in";
        host.accountMenu.tone = shell::AccountTone::Good;
        host.usageMeter.shown = true;
        host.usageMeter.text = "Weekly 62%";
        host.usageMeter.fraction = 0.62f;
        host.usageMeter.tone = shell::AccountTone::Good;
        host.now = std::chrono::steady_clock::now();
        facts.fps = 60.0f;
        facts.frameMs = 16.6;
        facts.playhead = "01:23.40";
        frames(4);
    }
    ~Bars() {
        look.close();
        ImGui::DestroyContext(ctx);
    }
    Bars(const Bars&) = delete;
    Bars& operator=(const Bars&) = delete;

    void frame() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        host.now += std::chrono::milliseconds(50);
        look.newFrame();
        ImGui::NewFrame();
        shell.draw(host, facts);
        ImGui::Render();
        if (look.isOpen()) {
            look.draw();
            return;
        }
        for (ImTextureData* t : ImGui::GetPlatformIO().Textures) {
            if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates) {
                t->SetTexID(static_cast<ImTextureID>(1));
                t->SetStatus(ImTextureStatus_OK);
            } else if (t->Status == ImTextureStatus_WantDestroy) {
                t->SetTexID(ImTextureID_Invalid);
                t->SetStatus(ImTextureStatus_Destroyed);
            }
        }
    }
    void frames(int n) {
        for (int i = 0; i < n; ++i) {
            frame();
        }
    }
    void move(ImVec2 at) {
        ImGui::GetIO().AddMousePosEvent(at.x, at.y);
        frame();
    }
    void click(ImVec2 at) {
        move(at);
        frame();
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frames(3);
    }
    struct Span {
        float x0 = 0.0f, x1 = 0.0f;
        [[nodiscard]] float mid() const { return (x0 + x1) * 0.5f; }
    };
    ImGuiWindow* bar(const char* name) {
        ImGuiWindow* w = ImGui::FindWindowByName(name);
        REQUIRE(w != nullptr);
        return w;
    }
    float midOf(const char* name) {
        const ImGuiWindow* w = bar(name);
        return w->Pos.y + w->Size.y * 0.5f;
    }
    // What can be clicked along a bar's middle line, by its id.
    std::map<ImGuiID, Span> along(const char* name) {
        const float y = midOf(name);
        std::map<ImGuiID, Span> out;
        for (float x = 1.0f; x < ImGui::GetIO().DisplaySize.x; x += 1.0f) {
            move(ImVec2(x, y));
            if (const ImGuiID id = ImGui::GetCurrentContext()->HoveredId; id != 0) {
                auto [it, fresh] = out.try_emplace(id, Span{x, x});
                it->second.x1 = x;
            }
        }
        return out;
    }
    // Every corner of what is drawn on a bar between two places along it.
    std::vector<ImVec2> drawn(const char* name, float from, float to) {
        std::vector<ImVec2> out;
        for (const ImDrawVert& v : bar(name)->DrawList->VtxBuffer) {
            if (v.pos.x >= from && v.pos.x <= to) {
                out.push_back(v.pos);
            }
        }
        return out;
    }
    // Where the thin upright lines of a bar are: each a box one point wide and as tall as `kTall`.
    static constexpr float kTall = 12.0f;
    std::vector<float> uprights(const char* name) {
        std::vector<float> out;
        const ImDrawList* dl = bar(name)->DrawList;
        for (int i = 0; i + 5 < dl->IdxBuffer.Size; i += 3) {
            ImRect box(ImVec2(FLT_MAX, FLT_MAX), ImVec2(-FLT_MAX, -FLT_MAX));
            for (int k = 0; k < 6; ++k) {
                box.Add(dl->VtxBuffer[dl->IdxBuffer[i + k]].pos);
            }
            if (box.GetWidth() == 1.0f && box.GetHeight() == kTall) {
                CHECK(box.GetCenter().y == midOf(name));
                CHECK(box.Min.x == std::floor(box.Min.x)); // on a whole point, so it is sharp at 1x and at 2x
                out.push_back(box.Min.x);
            }
        }
        return out;
    }
    void tellOne() {
        studio::Notification n;
        n.title = "Render finished";
        n.toast = false;
        (void)store.notify(std::move(n), host.now);
    }
    ImGuiID idIn(const char* name, const char* label, const char* under = nullptr) {
        ImGuiWindow* w = bar(name);
        return under == nullptr ? w->GetID(label) : ImHashStr(label, 0, w->GetID(under));
    }
};

const std::vector<const char*> kTabs = {"Overview", "Create", "Inspect", "Render", "Advanced"};

} // namespace

TEST_CASE("The top bar: every page and button can be clicked, in a large window and a small one", "[ui][shell][bars][real-input]") {
    for (const float width : {1720.0f, 1280.0f, 1000.0f, 860.0f}) {
        INFO("window " << width);
        Bars s(ImVec2(width, 700.0f));
        CHECK(s.bar(kTop)->Size.y == kit::metrics().projectBarHeight);
        const auto items = s.along(kTop);
        float end = 0.0f;
        for (const char* tab : kTabs) {
            INFO(tab);
            const auto it = items.find(s.idIn(kTop, tab, "workspaces"));
            REQUIRE(it != items.end());
            CHECK(it->second.x0 > end); // in order, none on another
            end = it->second.x1;
        }
        for (const char* id : {"###account-menu-button", "Go to...", "Perform", "##perform-menu"}) {
            INFO(id);
            const auto it = items.find(s.idIn(kTop, id));
            REQUIRE(it != items.end());
            CHECK(it->second.x0 > end);
            CHECK(it->second.x1 < width - 14.0f);
            end = it->second.x1;
        }
        const float y = s.midOf(kTop);
        s.click(ImVec2(items.at(s.idIn(kTop, "Render", "workspaces")).mid(), y));
        CHECK(s.store.workspace.current == shell::WorkspaceId::Render);
        s.click(ImVec2(items.at(s.idIn(kTop, "Perform")).mid(), y));
        CHECK(s.performs == 1);
        s.click(ImVec2(items.at(s.idIn(kTop, "##perform-menu")).mid(), y));
        CHECK(s.performs == 1);
        CHECK(ImGui::GetCurrentContext()->OpenPopupStack.Size == 1);
    }
}

// How often a full-width line of this color is drawn on the last point of `w`.
int linesUnder(const ImGuiWindow* w, ImU32 color) {
    const ImRect under(ImVec2(w->Pos.x, w->Pos.y + w->Size.y - 1.0f), ImVec2(w->Pos.x + w->Size.x, w->Pos.y + w->Size.y));
    int lines = 0;
    const ImDrawList* dl = w->DrawList;
    for (int i = 0; i + 5 < dl->IdxBuffer.Size; i += 3) {
        ImRect box(ImVec2(FLT_MAX, FLT_MAX), ImVec2(-FLT_MAX, -FLT_MAX));
        bool same = true;
        for (int k = 0; k < 6; ++k) {
            const ImDrawVert& v = dl->VtxBuffer[dl->IdxBuffer[i + k]];
            box.Add(v.pos);
            same = same && v.col == color;
        }
        if (same && box.Min.x == under.Min.x && box.Max.x == under.Max.x && box.Min.y == under.Min.y && box.Max.y == under.Max.y) {
            ++lines;
        }
    }
    return lines;
}

TEST_CASE("The menus and the top bar: in dark a line parts them, and the same one is under the bar and over the footer",
          "[ui][shell][bars]") {
    for (const ImVec2 size : {ImVec2(1440, 900), ImVec2(1120, 640)}) {
        for (const app::AppearanceTheme theme : {app::AppearanceTheme::Dark, app::AppearanceTheme::Light}) {
            Bars b(size, theme);
            const bool dark = theme == app::AppearanceTheme::Dark;
            INFO(size.x << (dark ? " dark" : " light"));
            const ImGuiWindow* menus = b.bar(kMenus);
            const ImGuiWindow* top = b.bar(kTop);
            CHECK(menus->Size.x == size.x);
            CHECK(menus->Pos.y + menus->Size.y == top->Pos.y); // nothing between them
            CHECK(menus->Size.y == ImGui::GetFrameHeight());   // and the row is no taller for its line
            CHECK(linesUnder(menus, palette().menuLine) == (dark ? 1 : 0));
            CHECK((palette().menuLine >> IM_COL32_A_SHIFT) == (dark ? 255u : 0u));
            CHECK(linesUnder(top, palette().divider) == 1);
            const ImGuiWindow* foot = b.bar(kFoot);
            CHECK(testui::dividers(foot, palette().divider).across == std::vector<float>{foot->Pos.y});
            const kit::PaletteTokens t = dark ? kit::darkTokens() : kit::lightTokens();
            if (dark) {
                CHECK(kit::contrast(t.menuLine, t.ground) >= 1.2);
                CHECK(kit::contrast(t.topBar, t.ground) >= 1.15); // the bar is lighter than the menus over it ...
                CHECK(kit::contrast(t.topBar, t.panel) >= 1.1);   // ... and than the page under it
                CHECK(t.bar == t.ground);                          // the bars over the picture are not
                CHECK(t.menuLine == t.divider); // one line, wherever something ends
            }
        }
    }
}

TEST_CASE("The menus and the top bar: the line in the drawn picture", "[ui][shell][bars][gpu]") {
    for (const ImVec2 size : {ImVec2(1440, 900), ImVec2(1120, 640)}) {
        for (const bool light : {false, true}) {
            Bars b(size, light ? app::AppearanceTheme::Light : app::AppearanceTheme::Dark);
            b.look.open(light);
            b.move(ImVec2(size.x * 0.5f, size.y * 0.6f));
            b.frames(3);
            INFO(size.x << (light ? " light" : " dark"));
            const auto menus = static_cast<std::uint32_t>(b.bar(kMenus)->Size.y) * 2; // the picture is twice the points
            const auto width = static_cast<std::uint32_t>(size.x) * 2;
            const kit::PaletteTokens t = light ? kit::lightTokens() : kit::darkTokens();
            const auto picture = b.look.pixels();
            const auto is = [&picture](std::uint32_t x, std::uint32_t y, kit::Rgba want) {
                const std::uint8_t* p = &picture.rgba[(static_cast<std::size_t>(y) * picture.width + x) * 4];
                return std::abs(p[0] - want.r) <= 1 && std::abs(p[1] - want.g) <= 1 && std::abs(p[2] - want.b) <= 1;
            };
            std::uint32_t line = 0, above = 0, below = 0;
            for (std::uint32_t x = 0; x < width; ++x) {
                line += is(x, menus - 1, light ? t.ground : t.menuLine) && is(x, menus - 2, light ? t.ground : t.menuLine) ? 1 : 0;
                above += is(x, menus - 3, t.ground) ? 1 : 0;
                below += is(x, menus, t.topBar) ? 1 : 0;
            }
            CHECK(line == width);
            CHECK(above == width);
            CHECK(below == width);
        }
    }
}

TEST_CASE("The footer: the performance mark is at the far right, the bell before it, and each opens its window at itself", "[ui][shell][bars][real-input]") {
    Bars s(ImVec2(1280.0f, 700.0f));
    const auto items = s.along(kFoot);
    const auto info = items.at(s.idIn(kFoot, "###studio-fps"));
    const auto bell = items.at(s.idIn(kFoot, "###studio-bell"));
    CHECK(bell.x1 < info.x0);
    CHECK(info.x1 == 1280.0f - 8.0f); // the margin the footer has on its right
    const float y = s.midOf(kFoot);
    // Three digits, two or one: nothing in the footer shows the number, so nothing changes width.
    for (const float fps : {120.0f, 24.0f, 7.0f}) {
        s.facts.fps = fps;
        s.frames(2);
        const auto now = s.along(kFoot);
        CHECK(now.at(s.idIn(kFoot, "###studio-fps")).x0 == info.x0);
        CHECK(now.at(s.idIn(kFoot, "###studio-bell")).x0 == bell.x0);
    }
    // Its pop-up stands on the mark, wherever on it the click was.
    s.click(ImVec2(info.x0 + 2.0f, y));
    REQUIRE(ImGui::GetCurrentContext()->OpenPopupStack.Size == 1);
    s.frames(3);
    const ImGuiWindow* popover = ImGui::GetCurrentContext()->OpenPopupStack[0].Window;
    REQUIRE(popover != nullptr);
    CHECK(popover->Pos.x + popover->Size.x == info.x1);
    CHECK(popover->Pos.y + popover->Size.y <= s.bar(kFoot)->Pos.y);
    CHECK(popover->Pos.x >= 0.0f);
    s.click(ImVec2(300.0f, 300.0f));
    CHECK(ImGui::GetCurrentContext()->OpenPopupStack.Size == 0);
    s.tellOne();
    s.frames(2);
    s.click(ImVec2(bell.mid(), y));
    s.frames(2);
    const ImGuiWindow* centre = ImGui::FindWindowByName("Notifications###studio-notifications");
    REQUIRE(centre != nullptr);
    CHECK(centre->WasActive);
    CHECK(centre->Pos.x + centre->Size.x == bell.x1);
}

TEST_CASE("The footer: the bell shows a dot while something is unread, and nothing moves however much there is", "[ui][shell][bars][real-input]") {
    for (const float width : {1280.0f, 760.0f, 480.0f}) {
        Bars s(ImVec2(width, 700.0f));
        s.facts.message = "Saved the project, with as many words as the footer has room for";
        std::size_t told = 0;
        std::optional<std::tuple<float, float, float, float, std::vector<float>>> places;
        // Where the dot is, in the colour of the worst thing unread. Nothing else on the bell has that colour.
        const auto dot = [&](const Bars::Span& bell, ImU32 colour) {
            ImRect box(ImVec2(FLT_MAX, FLT_MAX), ImVec2(-FLT_MAX, -FLT_MAX));
            for (const ImDrawVert& v : s.bar(kFoot)->DrawList->VtxBuffer) {
                if (v.pos.x >= bell.x0 && v.pos.x <= bell.x1 + 1.0f && v.col == colour) {
                    box.Add(v.pos);
                }
            }
            return box;
        };
        for (const std::size_t count : {0, 1, 130}) {
            INFO("window " << width << ", " << count << " unread");
            for (; told < count; ++told) {
                s.tellOne();
            }
            s.frames(3);
            const auto now = s.along(kFoot);
            const auto info = now.at(s.idIn(kFoot, "###studio-fps"));
            const auto bell = now.at(s.idIn(kFoot, "###studio-bell"));
            s.move(ImVec2(width * 0.5f, 300.0f)); // off them: only what is always there is drawn
            s.frames(2);
            CHECK(info.x1 == width - 8.0f);
            CHECK(bell.x1 < info.x0);
            CHECK(s.drawn(kFoot, bell.x0 - 2.0f, bell.x0 + 1.0f).empty()); // the words end before it
            const std::vector<float> lines = s.uprights(kFoot);
            REQUIRE_FALSE(lines.empty());
            // In the middle, and no part of either. The pointer is on a button from one point before it, so `info.x0` is that.
            CHECK(lines.back() - bell.x1 == info.x0 + 1.0f - (lines.back() + 1.0f));
            const std::tuple here{bell.x0, bell.x1, info.x0, info.x1, lines};
            CHECK((!places || *places == here)); // the same pixels, whatever the count
            places = here;
            REQUIRE(s.store.notifications.unread() == std::min(count, studio::NotificationsSlice::kHistory));
            const ImRect at = dot(bell, palette().accent);
            CHECK((at.Min.x < at.Max.x) == (count > 0));
            if (count > 0) { // on the upper right of the bell, and inside its button
                CHECK(at.Min.x > bell.mid());
                CHECK(at.Max.x < bell.x1);
                CHECK(at.Max.y < s.midOf(kFoot));
                CHECK(at.Min.y > s.midOf(kFoot) - kit::metrics().footButton * 0.5f);
            }
        }
        // A problem is told apart, and nothing is there once all of it was read.
        const auto bell = s.along(kFoot).at(s.idIn(kFoot, "###studio-bell"));
        for (const auto& [severity, colour] : {std::pair{studio::Severity::Warning, palette().warning}, std::pair{studio::Severity::Error, palette().error}}) {
            studio::Notification n;
            n.severity = severity;
            n.toast = false;
            (void)s.store.notify(std::move(n), s.host.now);
            s.move(ImVec2(width * 0.5f, 300.0f));
            s.frames(2);
            CHECK(dot(bell, colour).Min.x > bell.mid());
            CHECK(dot(bell, palette().accent).Min.x == FLT_MAX);
        }
        s.store.markAllRead();
        s.frames(2);
        for (const ImU32 colour : {palette().accent, palette().warning, palette().error}) {
            CHECK(dot(bell, colour).Min.x == FLT_MAX);
        }
    }
}

TEST_CASE("The footer: a line stands between any two things on the left, and nowhere else", "[ui][shell][bars]") {
    for (const float width : {1600.0f, 900.0f, 520.0f}) {
        Bars s(ImVec2(width, 700.0f));
        for (unsigned set = 0; set < 32; ++set) {
            s.host.exporting = (set & 1u) != 0 ? "Exporting Tide Garden" : "";
            s.facts.playingLine = (set & 2u) != 0 ? "Playing a take" : "";
            s.facts.pausedForSpeed = (set & 4u) != 0;
            s.facts.message = (set & 8u) != 0 ? "Saved a copy" : "";
            s.facts.saving = (set & 16u) != 0;
            s.frames(3);
            INFO("window " << width << ", set " << set);
            std::vector<float> lines = s.uprights(kFoot);
            REQUIRE_FALSE(lines.empty());
            lines.pop_back(); // the one between the two buttons
            // The groups of letters: what is further apart than a space between words, or has a line between.
            const int items = 2 + static_cast<int>((set & 1u) != 0) + static_cast<int>((set & 2u) != 0) + static_cast<int>((set & 4u) != 0) +
                              static_cast<int>((set & 8u) != 0);
            if (width == 1600.0f) {
                CHECK(lines.size() == static_cast<std::size_t>(items - 1));
            } else {
                CHECK(lines.size() < static_cast<std::size_t>(items));
            }
            for (const float x : lines) {
                float before = 0.0f;
                float after = FLT_MAX;
                for (const ImVec2 v : s.drawn(kFoot, 1.0f, width - 90.0f)) {
                    if (v.x < x) {
                        before = std::max(before, v.x);
                    } else if (v.x > x + 1.0f) {
                        after = std::min(after, v.x);
                    }
                }
                CHECK(x - before >= 10.0f); // words on both sides, as far off on the one as on the other
                CHECK(x - before <= 14.0f);
                CHECK(after - x - 1.0f >= 10.0f);
                CHECK(after - x - 1.0f <= 14.0f);
            }
        }
    }
}

namespace {

// Something by its words, where a person would click it.
ImVec2 words(const std::string& label, const std::string& window = {}) {
    e2e::Query q;
    q.label = label;
    q.window = window;
    q.exact = true;
    q.fullLabel = label.find("##") != std::string::npos;
    std::string drawn;
    for (const e2e::Item& i : e2e::ItemRegistry::get().items()) {
        drawn += i.window + ": " + i.label + "\n";
    }
    INFO(label << " in " << window << ", of\n" << drawn);
    const e2e::Item* item = e2e::ItemRegistry::get().find(q);
    REQUIRE(item != nullptr);
    return item->centre();
}

void tell(Bars& s, const char* title, const char* body, studio::Severity severity, const char* action = "") {
    studio::Notification n;
    n.title = title;
    n.body = body;
    n.source = "Render";
    n.severity = severity;
    n.actionCommand = action;
    (void)s.store.notify(std::move(n), s.host.now);
}

void accounts(Bars& s) {
    auto& menu = s.host.accountMenu;
    menu.rows = {{"a", "Studio", "Signed in", "studio@example.com", shell::AccountTone::Good, true},
                 {"b", "Second", "Signed out", "", shell::AccountTone::Warning, false}};
}

struct Registry {
    Registry() { e2e::ItemRegistry::get().enable(true); }
    ~Registry() { e2e::ItemRegistry::get().enable(false); }
};

} // namespace

TEST_CASE("Notices, Go to and the account menu answer the mouse", "[ui][shell][bars][real-input]") {
    Bars s(ImVec2(1280.0f, 700.0f));
    const Registry registry;
    accounts(s);
    std::string chosen;
    s.host.accountMenu.choose = [&](const std::string& id) { chosen = id; };
    s.shell.openAccountMenu();
    s.frames(3);
    s.click(words("Second"));
    CHECK(chosen == "b");

    tell(s, "Render finished", "Night garden, 4:12", studio::Severity::Info, shell::cmd::kPerform);
    s.frames(3);
    s.click(words("Perform", "##toast1")); // what it offers
    CHECK(s.performs == 1);
    CHECK(s.store.notifications.toasts(s.host.now).empty());

    tell(s, "Render stopped", "The disk is full.", studio::Severity::Error);
    s.frames(3);
    const ImGuiWindow* toast = ImGui::FindWindowByName("##toast2");
    REQUIRE(toast != nullptr);
    s.click(ImVec2(toast->Pos.x + toast->Size.x - 22.0f, toast->Pos.y + 20.0f));
    CHECK(s.store.notifications.toasts(s.host.now).empty());

    s.shell.openNotifications();
    s.frames(3);
    REQUIRE(s.store.notifications.unread() == 2);
    s.click(words("Mark all read"));
    CHECK(s.store.notifications.unread() == 0);
    s.click(words("Clear"));
    CHECK(s.store.notifications.history.empty());
    const ImGuiWindow* list = ImGui::FindWindowByName("Notifications###studio-notifications");
    REQUIRE(list != nullptr);
    s.click(ImVec2(list->Pos.x + list->Size.x - 25.0f, list->Pos.y + 26.0f));
    s.frames(2);
    CHECK_FALSE(list->WasActive);

    s.shell.openPalette("Perform");
    s.frames(3);
    s.click(words("Perform##row"));
    CHECK(s.performs == 2);
    s.frames(2);
    CHECK(ImGui::GetCurrentContext()->OpenPopupStack.Size == 0);
}

TEST_CASE("The top bar and the footer: pictures", "[.shell-bars-look]") {
    const char* dir = std::getenv("AVGEN_LOOK_DIR");
    if (dir == nullptr) {
        SKIP("AVGEN_LOOK_DIR is not set");
    }
    const std::filesystem::path out(dir);
    std::filesystem::create_directories(out);
    for (const auto theme : {app::AppearanceTheme::Dark, app::AppearanceTheme::Light}) {
        const std::string tail = theme == app::AppearanceTheme::Dark ? ".png" : "-light.png";
        for (const float width : {1600.0f, 900.0f}) {
            if (width > 1000.0f) {
                Bars w(ImVec2(1100.0f, 620.0f), theme);
                w.look.open(theme == app::AppearanceTheme::Light);
                accounts(w);
                w.host.banners.push_back({shell::ShellBanner::Tone::Warning, "This project was changed outside Studio.",
                                          {{"Load again", [] {}}, {"Keep mine", [] {}}}});
                tell(w, "Render finished", "Night garden, 4:12", studio::Severity::Info, shell::cmd::kPerform);
                tell(w, "Render stopped", "The disk is full. Free some space, then start it again from Jobs.", studio::Severity::Error);
                w.frames(20);
                w.look.save(out / ("4-notices" + tail));
                w.shell.openNotifications();
                w.frames(20);
                w.look.save(out / ("5-notifications" + tail));
                w.shell.toggleNotifications();
                w.shell.openAccountMenu();
                w.frames(20);
                w.look.save(out / ("6-account" + tail));
                w.click(ImVec2(300.0f, 400.0f));
                w.shell.openPalette();
                w.frames(20);
                w.look.save(out / ("7-go-to" + tail));
            }
            Bars s(ImVec2(width, 420.0f), theme);
            s.look.open(theme == app::AppearanceTheme::Light);
            studio::Notification n;
            n.title = "Render finished";
            n.toast = false;
            (void)s.store.notify(std::move(n), s.host.now);
            const std::string name = width > 1000.0f ? "1-wide" : "2-small";
            s.frames(4);
            s.look.save(out / (name + tail));
            if (width < 1000.0f) { // for a close look at the footer: something unread and everything on the left, then neither
                for (int i = 0; i < 11; ++i) {
                    s.tellOne();
                }
                s.host.exporting = "Exporting Tide Garden";
                s.facts.playingLine = "Playing a take";
                s.frames(4);
                s.look.save(out / ("8-footer-full" + tail));
                s.store.clearNotifications();
                s.host.exporting.clear();
                s.facts.playingLine.clear();
                s.frames(4);
                s.look.save(out / ("9-footer-quiet" + tail));
            }
            if (width > 1000.0f) {
                s.facts.fps = 22.0f;
                const ImGuiWindow* foot = s.bar(kFoot);
                s.click(ImVec2(s.along(kFoot).at(s.idIn(kFoot, "###studio-fps")).mid(), foot->Pos.y + foot->Size.y * 0.5f));
                s.frames(20);
                s.look.save(out / ("3-performance" + tail));
            }
        }
    }
}
