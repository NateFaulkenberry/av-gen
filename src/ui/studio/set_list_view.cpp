#include "ui/studio/set_list_view.hpp"

namespace avgen::ui::studio {

SetListView buildSetListView(const app::SetList& list, const app::WarmLedger& ledger, std::int64_t exeStamp,
                             const std::filesystem::path& openProject) {
    SetListView view;
    if (list.empty()) {
        view.empty = kSetListEmpty;
        return view;
    }
    const int current = list.indexOf(openProject);
    for (std::size_t i = 0; i < list.size(); ++i) {
        const app::SetListEntry& e = list.entries()[i];
        const app::EntryStatus st = app::entryStatus(e, ledger, exeStamp);
        SetListRow row;
        row.index = static_cast<int>(i);
        row.name = e.name;
        row.status = st.text;
        row.tone = st.health == app::EntryHealth::Ready ? Tone::Normal : Tone::Warn;
        row.current = static_cast<int>(i) == current;
        row.canCue = st.health != app::EntryHealth::Missing && !row.current;
        view.rows.push_back(std::move(row));
    }
    // Prev and next step round the list (Page Up and Page Down always did), so with two or more entries both are live.
    view.canPrev = view.canNext = list.size() >= 2 || (list.size() == 1 && current < 0);
    return view;
}

} // namespace avgen::ui::studio
