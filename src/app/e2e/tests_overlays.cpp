// Studio E2E: overlays, popovers and tooltips (spec category G). Each one opened by the pointer as a person would; it
// must appear inside the window, close with Escape and with a click outside, and leave nothing behind. Go live is
// never pressed (the Perform menu is opened and closed only).

#include "app/e2e/tests_common.hpp"

#include "app/application.hpp"
#include "ui/kit/icons.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

namespace avgen::app::e2e {

namespace {

constexpr const char* kStatusBar = "##studio-status-bar";

Query partOfId(std::string window, std::string part) {
    Query q;
    q.window = std::move(window);
    q.label = std::move(part);
    q.fullLabel = true;
    q.exact = false;
    return q;
}

// A popup opened with BeginPopup("##x") has a window named "##Popup_<hash>": find it by its id, which is "##x" hashed
// in the window that opened it.
ImGuiWindow* popupWindow(const std::string& part) {
    ImGuiContext* g = ImGui::GetCurrentContext();
    for (int i = 0; i < g->OpenPopupStack.Size; ++i) {
        const ImGuiPopupData& p = g->OpenPopupStack[i];
        if (p.Window == nullptr) {
            continue;
        }
        if (std::string(p.Window->Name).find(part) != std::string::npos) {
            return p.Window;
        }
        for (ImGuiWindow* w : g->Windows) {
            if (w->WasActive && ImHashStr(part.c_str(), 0, w->ID) == p.PopupId) {
                return p.Window;
            }
        }
    }
    return nullptr;
}

bool popupOpen(Driver&, const std::string& part) { return popupWindow(part) != nullptr; }

// The popup's window is inside Studio's window (not cut off at an edge).
std::optional<std::string> popupInside(Driver& d, const std::string& part) {
    ImGuiWindow* w = popupWindow(part);
    if (w == nullptr) {
        return fmt::format("no open popup {}", part);
    }
    const float W = d.windowWidth();
    const float H = d.windowHeight();
    if (w->Pos.x < -0.5f || w->Pos.y < -0.5f || w->Pos.x + w->Size.x > W + 0.5f || w->Pos.y + w->Size.y > H + 0.5f) {
        return fmt::format("the popup {} ({:.0f},{:.0f} {:.0f}x{:.0f}) runs outside the {:.0f}x{:.0f} window", part,
                           w->Pos.x, w->Pos.y, w->Size.x, w->Size.y, W, H);
    }
    return std::nullopt;
}

// Open with a click, check it, close with Escape; open again, close with a click on an empty part of the window.
void popoverTest(std::vector<TestDef>& out, const std::string& id, const std::string& title, const Query& opener,
                 const std::string& popup, bool home, std::vector<std::string> tags) {
    T t("overlays." + id, "overlays", title);
    t.screen("project bar / status bar").component(title).expect(
        "opens on a click, fits inside the window, closes on Escape and on a click outside, leaves nothing open");
    for (auto& tg : tags) {
        t.tag(tg);
    }
    if (home) {
        t.home();
    }
    t.click("open", opener)
        .waitFor("open", [popup](Driver& d) { return popupOpen(d, popup); }, popup + " to open", 3.0)
        .check("inside the window", [popup](Driver& d) { return popupInside(d, popup); })
        .capture("overlays-" + id)
        .key("Escape", "Escape")
        .waitFor("closed by Escape", [popup](Driver& d) { return !popupOpen(d, popup); }, popup + " to close", 3.0)
        .click("open again", opener)
        .waitFor("open again", [popup](Driver& d) { return popupOpen(d, popup); }, popup + " to open", 3.0)
        .step("click outside (the middle of the window's lower half)",
              [](Driver& d) { return d.clickAt(d.windowWidth() * 0.5f, d.windowHeight() * 0.7f); })
        .waitFor("closed by a click outside", [popup](Driver& d) { return !popupOpen(d, popup); }, popup + " to close",
                 3.0)
        .check("nothing open", nothingOpen)
        .check("no error logged", noErrorsLogged);
    out.push_back(t.take());
}

} // namespace

void addOverlayTests(std::vector<TestDef>& out) {
    popoverTest(out, "fps-popover", "the performance popover", partOfId(kStatusBar, "###studio-fps"), "##fps-popover", false,
                {"smoke"});
    popoverTest(out, "perform-menu", "the Perform button's menu (opened, never used)",
                partOfId(kProjectBar, "##perform-menu"), "##perform-menu-popup", false, {});
    popoverTest(out, "account-menu", "the Claude account menu", partOfId(kProjectBar, "##account-menu-button"),
                "##account-menu", false, {});

    // The bell by its id: its picture is a plain bell, or a bell with a dot and a count when something is unread.
    const auto bellButton = [] {
        Query q = in(kStatusBar, "###studio-bell");
        q.fullLabel = true;
        return q;
    };
    out.push_back(T("overlays.notifications", "overlays", "The bell opens Notifications and closes it again")
                      .screen("status bar")
                      .component("bell, Notifications window")
                      .expect("a click on the bell shows Notifications; a second click hides it")
                      .tag("smoke")
                      .click("the bell", bellButton())
                      .waitFor("Notifications shown", [](Driver& d) { return d.windowOpen(kNotifications); },
                               "Notifications", 3.0)
                      .capture("overlays-notifications")
                      .click("the bell again", bellButton())
                      .waitFor("hidden", [](Driver& d) { return !d.windowOpen(kNotifications); },
                               "Notifications to hide", 3.0)
                      .take());

    out.push_back(T("overlays.tooltip-switcher", "overlays", "Hovering a workspace on the switcher shows its tooltip")
                      .screen("project bar")
                      .component("workspace switcher tooltip")
                      .expect("after hovering Render for a moment a tooltip is shown, inside the window; moving away "
                              "hides it")
                      .step("project", needProject, 20.0)
                      .hover("hover Render", in(kProjectBar, "Render"))
                      .frames("the tooltip delay", 60)
                      .check("a tooltip is shown, inside the window",
                             [](Driver& d) -> std::optional<std::string> {
                                 ImGuiContext* g = ImGui::GetCurrentContext();
                                 for (ImGuiWindow* w : g->Windows) {
                                     if (w->WasActive && (w->Flags & ImGuiWindowFlags_Tooltip) != 0) {
                                         if (w->Pos.x < 0 || w->Pos.x + w->Size.x > d.windowWidth() + 0.5f ||
                                             w->Pos.y + w->Size.y > d.windowHeight() + 0.5f) {
                                             return fmt::format("the tooltip runs outside the window ({:.0f},{:.0f} "
                                                                "{:.0f}x{:.0f})",
                                                                w->Pos.x, w->Pos.y, w->Size.x, w->Size.y);
                                         }
                                         return std::nullopt;
                                     }
                                 }
                                 return std::string("no tooltip after hovering Render for a second");
                             })
                      .step("move away", [](Driver& d) { return d.moveTo(d.windowWidth() * 0.5f, d.windowHeight() * 0.6f); })
                      .frames("hide", 6)
                      .check("the tooltip is gone",
                             [](Driver&) -> std::optional<std::string> {
                                 ImGuiContext* g = ImGui::GetCurrentContext();
                                 for (ImGuiWindow* w : g->Windows) {
                                     if (w->WasActive && (w->Flags & ImGuiWindowFlags_Tooltip) != 0) {
                                         return std::string("the tooltip stayed after the pointer left");
                                     }
                                 }
                                 return std::nullopt;
                             })
                      .take());
}

} // namespace avgen::app::e2e
