#include "ui/workspace/show_setup_logic.hpp"

#include <fmt/format.h>

namespace avgen::ui::workspace {

SectionState sectionState(SetupSection section, const SetupFacts& facts) {
    SectionState s;
    switch (section) {
    case SetupSection::Outputs:
    case SetupSection::Projection:
        s.editable = facts.projectOpen;
        s.note = showStartsNote(facts);
        return s;
    case SetupSection::Devices:
    case SetupSection::Quality:
        if (!facts.liveEditor) {
            s.editable = false;
            s.note = "Live input and live quality are for the live editor.";
            return s;
        }
        [[fallthrough]];
    case SetupSection::SetList:
        break;
    }
    if (!facts.projectOpen) {
        s.editable = false;
        s.note = "Open a project first.";
    } else if (facts.showActive) {
        s.editable = false;
        s.note = kShowRunningNote;
    }
    return s;
}

std::string showStartsNote(const SetupFacts& facts) {
    if (facts.performanceMode) {
        return "Performance mode is on."; // not reachable from this page; said for completeness
    }
    if (facts.showActive) {
        std::string why;
        for (const std::string& r : facts.showReasons) {
            why += (why.empty() ? "" : ", ") + r;
        }
        return fmt::format("A show is running ({}). Close every output, share and the projection to end it.",
                           why.empty() ? "output" : why);
    }
    return "Opening an output, a share or the projection starts a show: the banner reads SHOW, the assistant's task is "
           "held, and renders wait.";
}

std::string setListSummary(const SetupFacts& facts) {
    if (facts.setListEntries == 0) {
        return "The set list is empty: Page Up, Page Down and a MIDI program change will cue nothing.";
    }
    std::string text = fmt::format("{} in the set list", facts.setListEntries);
    if (facts.setListCold > 0) {
        text += fmt::format(", {} cold (the first cue may hitch)", facts.setListCold);
    }
    if (facts.setListMissing > 0) {
        text += fmt::format(", {} with the file missing", facts.setListMissing);
    }
    return text + ".";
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
