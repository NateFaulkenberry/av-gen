#include "ui/workspace/show_setup_logic.hpp"

#include <fmt/format.h>

namespace avgen::ui::workspace {

bool sectionEditable(SetupSection section, const SetupFacts& facts) {
    switch (section) {
    case SetupSection::Outputs:
    case SetupSection::Projection:
        return facts.projectOpen;
    case SetupSection::Devices:
    case SetupSection::Quality:
        return facts.liveEditor && facts.projectOpen && !facts.showActive;
    case SetupSection::SetList:
        return facts.projectOpen && !facts.showActive;
    }
    return false;
}

std::string pageNote(const SetupFacts& facts) {
    if (!facts.projectOpen) {
        return "Open a project first.";
    }
    if (facts.showActive) {
        return kShowRunningNote;
    }
    return facts.liveEditor ? std::string() : std::string("Live input and live quality are for the live editor.");
}

std::string setListSummary(const SetupFacts& facts) {
    if (facts.setListEntries == 0) {
        return "No projects in the set list";
    }
    std::string text = facts.setListEntries == 1 ? std::string("1 project in the set list")
                                                 : fmt::format("{} projects in the set list", facts.setListEntries);
    if (facts.setListMissing > 0) {
        text += fmt::format(", {} not found", facts.setListMissing);
    }
    return text;
}

GoLiveRow goLiveRow(const SetupFacts& facts) {
    GoLiveRow row;
    row.summary = setListSummary(facts);
    if (!facts.projectOpen) {
        row.reason = "Open a project first";
    } else if (facts.performanceMode) {
        row.reason = "Performance mode is already on";
    } else {
        row.enabled = true;
    }
    return row;
}

} // namespace avgen::ui::workspace
