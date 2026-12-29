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
    if (stale_ || folder != folder_ || now - read_ > std::chrono::seconds(1)) {
        const bool opened = folder != folder_ || now - read_ > std::chrono::seconds(3);
        stale_ = false;
        folder_ = folder;
        read_ = now;
        found_.clear();
        if (!folder.empty()) {
            if (opened) {
                take::recoverCutTakes(folder);
            }
            found_ = take::listTakes(folder);
        }
    }
    (void)repair;
    return takesView(found_, busyName);
}

} // namespace avgen::ui::workspace
