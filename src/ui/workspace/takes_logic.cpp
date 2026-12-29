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

TakesView TakesShelf::view(const std::filesystem::path& folder, const std::string& busyName,
                           std::chrono::steady_clock::time_point now, bool repair) {
    const bool opened = folder != folder_ || now - read_ > std::chrono::seconds(3);
    if (opened) {
        repaired_ = false;
    }
    const bool mend = repair && !repaired_;
    if (stale_ || mend || folder != folder_ || busyName != busy_ || now - read_ > std::chrono::seconds(1)) {
        stale_ = false;
        folder_ = folder;
        busy_ = busyName; // a take that has just ended is on the disk by now
        read_ = now;
        found_.clear();
        if (!folder.empty()) {
            if (mend) {
                take::recoverCutTakes(folder);
            }
            found_ = take::listTakes(folder);
        }
        repaired_ = repaired_ || mend;
    }
    return takesView(found_, busyName);
}

} // namespace avgen::ui::workspace
