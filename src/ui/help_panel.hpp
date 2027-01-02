#pragma once

// The Help panel (§2, §3, §28) and the contextual-help entry point (§11).
//
// A dedicated native panel, following the editor's own conventions: it is a row in the same panel
// registry every other panel is in, it docks like the others, and it is drawn from the same
// `drawPanels` loop. Not a browser, not a web view -- §48 is explicit, and so is the rest of this
// application.
//
// The panel knows nothing about documentation content. It draws whatever `help::HelpDatabase` has
// loaded, which is a directory of markdown files. Adding, rewriting or reorganising a topic never
// touches this file -- which is the requirement §6 actually states.

#include "help/database.hpp"

#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui {

// ---- the sidebar's rows, as data (ADR-361) ---------------------------------------------------
//
// The sidebar lists every topic twice over: once under "Recently viewed" and once under its
// category. Dear ImGui derives a widget's id from the id stack plus its label, and
// `CollapsingHeader` does NOT push the id stack -- `ImGuiTreeNodeFlags_CollapsingHeader` carries
// `NoTreePushOnOpen`, and `Indent` has no id effect at all. So both lists sat at the identical
// stack depth and two `Selectable`s for one document produced one id. That is the
// "2 visible items with conflicting ID" the owner sees, and it fires as soon as somebody opens a
// topic in the default-open "Getting Started" category and then expands "Recently viewed".
//
// The fix is that a row's identity is (which list, which document) rather than (which document),
// so each group carries the scope the panel pushes before drawing it. It is a free function
// rather than a private method because a test can then assert the property that was violated --
// no two rows share an identity -- over the real database, which a test that drove ImGui could
// not do without a context and a frame.
struct HelpSidebarGroup {
    std::string scope;       // pushed with ImGui::PushID before the group's rows are drawn
    std::string title;       // the CollapsingHeader's label
    bool defaultOpen = false;
    std::vector<const help::HelpDocument*> documents;
};

// `recent` is most-recent-first; ids the database does not know are dropped rather than drawn as
// a blank row. The returned pointers belong to the database and are valid for as long as it is.
[[nodiscard]] std::vector<HelpSidebarGroup> helpSidebarGroups(const help::HelpDatabase& db,
                                                              std::span<const std::string> recent);

class HelpPanel {
public:
    HelpPanel();
    ~HelpPanel();
    HelpPanel(const HelpPanel&) = delete;
    HelpPanel& operator=(const HelpPanel&) = delete;

    // Loads content the first time it is called, from the directories `help::HelpDatabase` looks
    // in. Safe to call every frame.
    void ensureLoaded();

    void draw();

    // §11: go straight to a topic. Opens the panel if it is closed. An unknown id is searched for
    // instead of being silently ignored, because the caller had a reason to ask.
    void open(std::string_view documentId);

    [[nodiscard]] const help::HelpDatabase& database() const { return db_; }
    [[nodiscard]] bool loaded() const { return loaded_; }

    // Set by ControlPanel so the panel can open itself when a contextual link is followed. Null is
    // fine; the link then navigates without opening anything.
    bool* openFlag = nullptr;

private:
    void drawToolbar();
    void drawSidebar();
    void drawArticle();
    void drawDocument(const help::HelpDocument& doc);
    void drawSearchResults();
    void drawShortcutTable();

    // AVGEN_HELP_SELFTEST=1: drive the panel from inside its own draw, one step per frame, so the
    // parts a mouse would reach get exercised in a run rather than only in a unit test. See the
    // implementation for what it covers and what it cannot.
    void stepSelfTest();

    void navigate(std::string_view documentId, bool recordHistory = true);
    void goBack();
    void goForward();
    void runSearch();
    void registerPanelFeatures();

    help::HelpDatabase db_;
    bool loaded_ = false;

    std::string current_;                // the topic being shown; empty means the home page
    std::vector<std::string> history_;   // every topic visited, oldest first
    std::size_t historyPos_ = 0;         // where in it we are; history_.size() means the home page
    std::vector<std::string> recent_;    // most recent first, deduplicated, capped

    bool listShown_ = true;              // a narrow panel shows the topics or the article, not both

    char search_[192] = {};
    std::vector<help::SearchResult> results_;
    std::string status_;

    int selfTestStep_ = -1; // -1 until ensureLoaded decides whether the self-test is on
    int selfTestFailures_ = 0;
};

// Opens a topic in whichever HelpPanel drew most recently; nothing when there is none, as in a run without a window.
void helpOpen(std::string_view documentId);

// The help mark at the right end of the line just drawn: opens the topic about this panel. One per panel.
void helpMark(std::string_view documentId);

} // namespace avgen::ui
