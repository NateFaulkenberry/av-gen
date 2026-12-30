#include "ui/workspace/show_setup_workspace.hpp"

#include "ui/kit/fonts.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/theme.hpp"

#include <fmt/format.h>
#include <imgui_internal.h>

#include <algorithm>

namespace avgen::ui::workspace {

namespace {

constexpr const char* kBodyWindow = "Show setup###setup.body";

void muted(const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

void call(const std::function<void()>& f) {
    if (f) {
        f();
    }
}

} // namespace

void ShowSetupWorkspace::section(const char* title, const SectionState& state) {
    ImGui::Spacing();
    {
        kit::StrongScope strong;
        ImGui::TextUnformatted(title);
    }
    if (!state.note.empty()) {
        muted(state.note);
    }
    ImGui::Spacing();
}

void ShowSetupWorkspace::draw(ImGuiID dockspace) {
    ImGuiWindowClass cls;
    cls.DockNodeFlagsOverrideSet = ImGuiDockNodeFlags_NoTabBar | ImGuiDockNodeFlags_NoDockingSplit;
    ImGui::SetNextWindowClass(&cls);
    ImGui::SetNextWindowDockID(dockspace, ImGuiCond_Always);
    if (ImGui::Begin(kBodyWindow, nullptr,
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoScrollbar)) {
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 16.0f);
        const float left = ImGui::GetCursorPosX();
        const float width = std::min(kColumnWidth, ImGui::GetContentRegionAvail().x - 32.0f);
        const SetupFacts facts = host.facts ? host.facts() : SetupFacts{};
        // The top of the page stays put while the sections scroll: the ways into a show, and the way out of a
        // projection, are always in the same place.
        ImGui::BeginChild("##setup.head", ImVec2(width, 0.0f), ImGuiChildFlags_AutoResizeY);
        {
            kit::StrongScope strong;
            ImGui::TextUnformatted("Show setup");
        }
        muted("Everything a show needs, set up before you go live. Nothing here changes the project's picture.");
        ImGui::Separator();
        drawGoLive(facts);
        ImGui::Separator();
        ImGui::EndChild();
        ImGui::SetCursorPosX(left);
        ImGui::BeginChild("##setup.column", ImVec2(width, 0.0f), ImGuiChildFlags_None);
        if (host.setCompact) {
            host.setCompact(true);
        }
        const SectionState setList = sectionState(SetupSection::SetList, facts);
        section("Set list", setList);
        drawSetList(setList);
        ImGui::Separator();

        section("Takes", SectionState{true, std::string()});
        takes_.draw(host);
        ImGui::Separator();

        // Devices (tier X): not during a show.
        const SectionState devices = sectionState(SetupSection::Devices, facts);
        section("Devices", devices);
        ImGui::BeginDisabled(!devices.editable);
        call(host.drawAudio);
        ImGui::Spacing();
        call(host.drawMidi);
        ImGui::Spacing();
        call(host.drawOsc);
        ImGui::EndDisabled();
        ImGui::Separator();

        // Outputs and shares: always reachable, because they are how an output-made show ends.
        const SectionState outputs = sectionState(SetupSection::Outputs, facts);
        section("Outputs and shares", outputs);
        ImGui::BeginDisabled(!outputs.editable);
        call(host.drawOutputs);
        ImGui::EndDisabled();
        ImGui::Separator();

        const SectionState projection = sectionState(SetupSection::Projection, facts);
        section("Projection", SectionState{projection.editable, std::string()}); // the Outputs note covers it
        ImGui::BeginDisabled(!projection.editable);
        call(host.drawProjection);
        ImGui::EndDisabled();
        ImGui::Separator();

        const SectionState quality = sectionState(SetupSection::Quality, facts);
        section("Live quality", quality);
        ImGui::BeginDisabled(!quality.editable);
        call(host.drawQuality);
        ImGui::Spacing();
        call(host.drawFeel);
        ImGui::EndDisabled();
        ImGui::Separator();

        if (host.setCompact) {
            host.setCompact(false);
        }
        ImGui::EndChild();
    }
    ImGui::End();
}

void ShowSetupWorkspace::drawSetList(const SectionState& state) {
    const studio::SetListView view = host.setList ? host.setList() : studio::SetListView{};
    ImGui::BeginDisabled(!state.editable);
    if (view.rows.empty()) {
        muted(view.empty.empty() ? std::string(studio::kSetListEmpty) : view.empty);
    }
    for (const studio::SetListRow& row : view.rows) {
        ImGui::PushID(row.index);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(fmt::format("{}  {}", row.index + 1, row.name).c_str());
        ImGui::SameLine(260.0f);
        ImGui::BeginDisabled(row.index == 0);
        if (ImGui::ArrowButton("##up", ImGuiDir_Up) && host.moveEntry) {
            host.moveEntry(static_cast<std::size_t>(row.index), -1);
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(row.index + 1 >= static_cast<int>(view.rows.size()));
        if (ImGui::ArrowButton("##down", ImGuiDir_Down) && host.moveEntry) {
            host.moveEntry(static_cast<std::size_t>(row.index), +1);
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::SmallButton("Remove") && host.removeEntry) {
            host.removeEntry(static_cast<std::size_t>(row.index));
        }
        if (!row.status.empty()) {
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, row.tone == studio::Tone::Warn ? palette().warning : palette().textMuted);
            ImGui::TextUnformatted(row.status.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::PopID();
    }
    ImGui::Spacing();
    if (ImGui::Button("Add the open project") && host.addOpenProject) {
        host.addOpenProject();
    }
    ImGui::SameLine();
    if (ImGui::Button("Add a project...") && host.addFromFile) {
        host.addFromFile();
    }
    ImGui::EndDisabled();
}

void ShowSetupWorkspace::drawGoLive(const SetupFacts& facts) {
    const GoLiveRow row = goLiveRow(facts);
    muted(row.summary);
    ImGui::Spacing();
    ImGui::BeginDisabled(!row.enabled);
    if (ImGui::Button("Go live...") && host.goLive) {
        host.goLive();
    }
    ImGui::EndDisabled();
    if (!row.enabled && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("%s", row.reason.c_str());
    }
    if (host.drawProjectionButton) {
        ImGui::SameLine();
        ImGui::BeginDisabled(!sectionState(SetupSection::Projection, facts).editable);
        host.drawProjectionButton();
        ImGui::EndDisabled();
    }
}

} // namespace avgen::ui::workspace
