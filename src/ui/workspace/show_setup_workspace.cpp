#include "ui/workspace/show_setup_workspace.hpp"

#include "ui/kit/icons.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <span>

namespace avgen::ui::workspace {

namespace {

constexpr const char* kBodyWindow = "Show setup###setup.body";

// Two ids: the click that stops must not also press the Start that takes its place.
constexpr const char* kStart = "Start projection##projection";
constexpr const char* kStop = "Stop projection##projection";

} // namespace

void ShowSetupWorkspace::draw(ImGuiID dockspace) {
    ImGuiWindowClass cls;
    cls.DockNodeFlagsOverrideSet = ImGuiDockNodeFlags_NoTabBar | ImGuiDockNodeFlags_NoDockingSplit;
    ImGui::SetNextWindowClass(&cls);
    ImGui::SetNextWindowDockID(dockspace, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    const bool open = ImGui::Begin(kBodyWindow, nullptr,
                                   ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoScrollbar |
                                       ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    if (open) {
        const SetupFacts facts = host.facts ? host.facts() : SetupFacts{};
        if (host.refresh) {
            host.refresh();
        }
        drawBar(facts);
        if (const std::string note = pageNote(facts); !note.empty()) {
            (void)kit::pageNotice("##note", kit::Tone::Muted, note);
        }
        kit::beginPageBody("##setup.body");
        const auto cards = [&facts](const ShowSetupHost::DrawCards& draw, SetupSection section) {
            if (draw) {
                draw(!sectionEditable(section, facts));
            }
        };
        static constexpr std::array<float, 4> kShares{1.1f, 1.0f, 1.0f, 1.0f};
        const int columns = kit::columnsFor(ImGui::GetContentRegionAvail().x + 2.0f * kit::metrics().pageMargin);
        // What comes in, what goes out, what is played: the first two columns, and the last two, fold into one.
        if (kit::beginColumns("##cards", std::span(kShares).first(static_cast<std::size_t>(columns)))) {
            cards(host.drawSound, SetupSection::Devices);
            if (columns == 4) {
                kit::nextColumn();
            }
            cards(host.drawControl, SetupSection::Devices);
            if (columns > 1) {
                kit::nextColumn();
            }
            cards(host.drawProjection, SetupSection::Projection);
            cards(host.drawOutputs, SetupSection::Outputs);
            cards(host.drawQuality, SetupSection::Quality);
            if (columns > 2) {
                kit::nextColumn();
            }
            drawSetList(!sectionEditable(SetupSection::SetList, facts));
            drawTakes();
            kit::endColumns();
        }
        kit::endPageBody();
    }
    ImGui::End();
}

// The ways into a show, and the way out of a projection, stay put while the cards scroll.
void ShowSetupWorkspace::drawBar(const SetupFacts& facts) {
    const GoLiveRow live = goLiveRow(facts);
    const bool on = host.projecting && host.projecting();
    const auto gate = [](bool enabled, const std::string& reason) {
        return enabled ? session::Gate::ok() : session::Gate{session::GateState::Disabled, reason, {}};
    };
    const auto look = [](bool stop) {
        return kit::ButtonLook{.kind = stop ? kit::ButtonKind::Danger : kit::ButtonKind::Normal, .size = kit::ButtonSize::Page,
                               .icon = stop ? kit::icon::kStop : kit::icon::kProjector};
    };
    const std::array<kit::PageAction, 2> actions{{
        {.label = on ? kStop : kStart,
         .kind = look(on).kind,
         .icon = look(on).icon,
         .tooltip = on ? "Closes the projection window" : kStartsShow,
         .gate = gate(sectionEditable(SetupSection::Projection, facts), "Open a project first"),
         .width = std::max(kit::buttonSize(kStart, look(false)).x, kit::buttonSize(kStop, look(true)).x)},
        {.label = "Go live...",
         .kind = kit::ButtonKind::Primary,
         .icon = kit::icon::kPerform,
         .gate = gate(live.enabled, live.reason)},
    }};
    const int pressed = kit::pageBar("##bar", "Show setup", live.summary, actions);
    if (const auto& act = on ? host.stopProjection : host.startProjection; pressed == 0 && act) {
        act();
    }
    if (pressed == 1 && host.goLive) {
        host.goLive();
    }
}

void ShowSetupWorkspace::drawSetList(bool locked) {
    const studio::SetListView view = host.setList ? host.setList() : studio::SetListView{};
    const auto missing =
        std::count_if(view.rows.begin(), view.rows.end(), [](const auto& r) { return r.tone == studio::Tone::Warn; });
    kit::Heading state{.text = view.rows.empty() ? std::string("Empty") : std::to_string(view.rows.size())};
    if (missing > 0) {
        state = {.text = missing == 1 ? std::string("1 file not found") : fmt::format("{} files not found", missing),
                 .tone = kit::Tone::Warning};
    }
    if (kit::beginCard({.id = "Set list", .title = "Set list", .state = state, .locked = locked})) {
        int moved = -1;
        int delta = 0;
        int removed = -1;
        for (const studio::SetListRow& row : view.rows) {
            const auto at = [&](bool can, const char* why) {
                return can ? session::Gate::ok() : session::Gate{session::GateState::Disabled, why, {}};
            };
            const std::array<kit::RowMark, 3> marks{{
                {.id = "##up", .glyph = kit::icon::kUp, .tooltip = "Move up", .gate = at(row.index > 0, "It is the first")},
                {.id = "##down", .glyph = kit::icon::kDown, .tooltip = "Move down",
                 .gate = at(row.index + 1 < static_cast<int>(view.rows.size()), "It is the last")},
                {.id = "##remove", .glyph = kit::icon::kClose, .tooltip = "Remove from the set list"},
            }};
            const int pressed = kit::listRow(std::to_string(row.index).c_str(),
                                             {.name = row.name, .number = row.index + 1, .detail = row.status,
                                              .first = row.index == 0,
                                              .detailTone = row.tone == studio::Tone::Warn ? kit::Tone::Warning : kit::Tone::Muted},
                                             marks);
            if (pressed == 0 || pressed == 1) {
                moved = row.index;
                delta = pressed == 0 ? -1 : 1;
            } else if (pressed == 2) {
                removed = row.index;
            }
        }
        if (moved >= 0 && host.moveEntry) {
            host.moveEntry(static_cast<std::size_t>(moved), delta);
        }
        if (removed >= 0 && host.removeEntry) {
            host.removeEntry(static_cast<std::size_t>(removed));
        }
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 6.0f);
        if (kit::button("Add the open project") && host.addOpenProject) {
            host.addOpenProject();
        }
        const float next = kit::buttonSize("Add a project...").x;
        ImGui::SameLine();
        if (ImGui::GetContentRegionAvail().x < next) {
            ImGui::NewLine();
        }
        if (kit::button("Add a project...") && host.addFromFile) {
            host.addFromFile();
        }
    }
    kit::endCard();
}

void ShowSetupWorkspace::drawTakes() {
    const TakesView view = host.takes ? host.takes() : TakesView{};
    if (kit::beginCard({.id = "Takes", .title = "Takes",
                        .state = {.text = view.rows.empty() ? std::string("None") : std::to_string(view.rows.size())}})) {
        takes_.draw(host, view);
    }
    kit::endCard();
}

} // namespace avgen::ui::workspace
