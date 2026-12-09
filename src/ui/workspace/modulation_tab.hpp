#pragma once

// The Edit workspace's Modulation tab (ADR-2433; plan Phase E, E-6): the project's routes and what moves them.
//
//   ┌ filter ____  [Showing routes for nodes/fog/density  Show all]   3 routes ─────────────────────────────────────┐
//   │ on  Route                                   Depth            Op        ┌ New route ───────────────────────────┐ │
//   │ [x] audio.bass -> nodes/fog/density  dead   ▮▮▮▯▯ +0.50      add  ⌄ ✕  │ Source [audio.bass        ▾]         │ │
//   │     gain 2, curve exp                                                  │ Target [nodes/fog/density ▾]         │ │
//   │ [x] audio.kick -> env/exposure              ▮▮▯▯▯ +0.20      add  ⌄ ✕  │ Depth ▮▮▮▮▯ +1.00   Op [add ▾]      │ │
//   │                                                                        │ ▸ Chain  [Make route]                │ │
//   └────────────────────────────────────────────────────────────────────────┴──────────────────────────────────────┘ │
//
// Everything is a Session call. A depth drag is one `GestureTransaction` (one history entry; Esc commits nothing),
// create and remove are one call and one entry each, the remove confirm is built into the row (two clicks, tied to the
// route it was armed on), and a tool the live policy or a task's writer lock holds back is drawn disabled with the
// engine's own reason. A row's Edit opens the form on that route (ADR-2434): source, op, polarity and chain change in place
// through `modulation.set_route`, one history entry; the target and depth are not part of it. A route its owner remakes
// has no Edit. "Copy" still makes a twin.
//
// The property row's route badge opens this tab on that row's routes (`EditWorkspace::showTab` with a focus path).

#include "ui/edit/modulation_logic.hpp"
#include "ui/edit/modulation_session.hpp"
#include "ui/edit/param_search.hpp"
#include "ui/session/read_cache.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/store.hpp"

#include <chrono>
#include <set>
#include <string>
#include <vector>

namespace avgen::ui::workspace {

class ModulationTab {
public:
    using Clock = std::chrono::steady_clock;
    ModulationTab(session::SessionClient& client, studio::StudioStore& store, session::ReadCache& cache);

    // "Show in Modulation": the routes aimed at `path`, and a New route that starts there.
    void focus(const std::string& path);
    [[nodiscard]] const std::string& focusedPath() const { return focus_; }
    // Another project opened: nothing from the last one is shown.
    void reset();

    // Draws the tab body (inside the tab's window).
    void draw(Clock::time_point now);

    // For the gate log and a capture.
    [[nodiscard]] std::size_t routesShown() const { return shown_; }
    [[nodiscard]] const edit::RouteList& routes() const { return list_; }
    [[nodiscard]] edit::RouteDraft& draft() { return draft_; }
    [[nodiscard]] bool editing() const { return editing_.has_value(); }

private:
    void readRoutes();
    void drawHeader();
    void drawList(float width);
    void drawRow(const edit::RouteRow& row);
    void drawChain(const edit::RouteRow& row);
    void drawForm();
    void drawSourcePicker();
    void drawTargetPicker();
    void drawChainForm();
    bool chainFloat(const char* key, const char* label, float lo, float hi, const char* format);
    bool chainBool(const char* key, const char* label);
    bool chainChoice(const char* key, const char* label, const std::vector<std::string>& names);

    session::SessionClient* client_;
    studio::StudioStore* store_;
    session::ReadCache* cache_;
    edit::DepthGesture depth_;
    edit::RouteWrites writes_;
    edit::ParamSearch targets_;
    edit::RemoveConfirm confirm_;
    std::optional<edit::RouteRow> editing_; // the route the form is editing, as it was when Edit was pressed

    // the routes (revision-keyed `modulation.list`)
    const nlohmann::json* routesFrom_ = nullptr;
    std::optional<session::RevisionKey> routesKey_;
    edit::RouteList list_;
    std::vector<std::size_t> visible_;
    std::size_t shown_ = 0;
    std::string focus_;
    std::string filter_;
    std::set<int> expanded_;

    // the source picker (`signal.list`)
    std::string sourceQuery_;
    const nlohmann::json* signalsFrom_ = nullptr;
    std::vector<edit::SignalGroup> signals_;

    // the form
    edit::RouteDraft draft_;
    std::string targetQuery_;
    std::string autoTarget_; // the target the form took from the focus (replaced when the focus moves, not when typed)
    bool chainOpen_ = false;
    std::uint64_t generation_ = 0;
    Clock::time_point now_{};
};

} // namespace avgen::ui::workspace
