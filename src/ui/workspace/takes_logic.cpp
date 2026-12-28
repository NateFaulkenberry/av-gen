#include "ui/workspace/takes_logic.hpp"

namespace avgen::ui::workspace {

TakesView takesView(const std::vector<take::TakeSummary>& takes, const std::string& busyName) {
    TakesView view;
    for (const take::TakeSummary& t : takes) {
        TakeRow row;
        row.name = t.name;
        row.busy = !busyName.empty() && t.name == busyName;
        row.length = take::takeTimeText(t.seconds);
        if (row.busy) {
            row.status = "Recording";
            row.length.clear(); // the header has no length until it ends
        } else if (t.state != "complete" && t.state != "recovered") {
            row.status = "Unfinished";
            row.warn = true;
        } else if (t.state == "recovered") {
            row.status = "Recovered";
        } else if (!t.sound) {
            row.status = "No sound";
        }
        row.canPlay = !row.busy && (t.state == "complete" || t.state == "recovered");
        view.rows.push_back(std::move(row));
    }
    return view;
}

} // namespace avgen::ui::workspace
