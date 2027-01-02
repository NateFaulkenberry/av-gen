#include "ui/help_panel.hpp"

#include "core/american.hpp"

#include "ui/style.hpp"
#include "core/log.hpp"
#include "help/markdown.hpp"
#include "ui/editor_layout.hpp"
#include "ui/kit/controls.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/theme.hpp"

#include <SDL3/SDL_filesystem.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <imgui.h>

namespace avgen::ui {
namespace {

// The narrowest panel in which the topics and an article stand side by side with no heading cut.
constexpr float kBothFrom = 560.0f;

// The panel that drew most recently, for helpOpen(). A pointer rather than a singleton: the panel
// is owned by ControlPanel like every other panel, and this only exists so that a contextual link
// in a settings widget does not have to be plumbed a reference through four layers of drawing code.
HelpPanel* g_activePanel = nullptr;

kit::Tone statusTone(help::HelpStatus status) { return status == help::HelpStatus::Stable ? kit::Tone::Plain : kit::Tone::Warning; }

ImU32 spanColour(const help::InlineSpan& span) {
    const Palette& p = palette();
    switch (span.style) {
    case help::InlineSpan::Style::Link: return span.internal ? p.accent : p.textMuted;
    case help::InlineSpan::Style::Code:
    case help::InlineSpan::Style::Strong:
    case help::InlineSpan::Style::Emphasis:
    case help::InlineSpan::Style::Text: break;
    }
    return p.text;
}

// The face a run of words is set in.
ImFont* spanFont(const help::InlineSpan& span) {
    return span.style == help::InlineSpan::Style::Code     ? kit::monoFont()
           : span.style == help::InlineSpan::Style::Strong ? kit::strongFont()
                                                           : kit::uiFont();
}

// One word plus whatever whitespace follows it. Splitting here rather than on spaces alone keeps a
// run of spaces with the word before it, so wrapping never leaves a stray space at the start of a
// line.
std::vector<std::string> wordsOf(const std::string& text) {
    std::vector<std::string> out;
    std::size_t i = 0;
    while (i < text.size()) {
        std::size_t end = i;
        while (end < text.size() && text[end] != ' ') {
            ++end;
        }
        while (end < text.size() && text[end] == ' ') {
            ++end;
        }
        out.push_back(text.substr(i, end - i));
        i = end;
    }
    return out;
}

std::string trimRight(std::string s) {
    while (!s.empty() && s.back() == ' ') {
        s.pop_back();
    }
    return s;
}

// Styled runs, laid out word by word with manual wrapping.
//
// Strong words are in the strong face and code in the mono one. A link's words are text items, which still hit-test, so
// hover and click need no widget.
//
// Returns the id of a link that was clicked this frame, or empty.
std::string drawSpans(const std::vector<help::InlineSpan>& spans, float wrapWidth) {
    std::string clicked;
    const float startX = ImGui::GetCursorPosX();
    float lineWidth = 0.0f;
    bool firstOnLine = true;

    for (const help::InlineSpan& span : spans) {
        const ImU32 color = spanColour(span);
        ImGui::PushFont(spanFont(span), kit::metrics().fontUi);
        for (const std::string& word : wordsOf(span.text)) {
            const std::string drawn = word;
            const float advance = ImGui::CalcTextSize(drawn.c_str()).x;
            if (!firstOnLine && lineWidth + advance > wrapWidth) {
                ImGui::SetCursorPosX(startX);
                lineWidth = 0.0f;
                firstOnLine = true;
            } else if (!firstOnLine) {
                ImGui::SameLine(0.0f, 0.0f);
            }
            ImGui::PushStyleColor(ImGuiCol_Text, color);
            ImGui::TextUnformatted(drawn.c_str());
            ImGui::PopStyleColor();
            if (span.style == help::InlineSpan::Style::Link && span.internal) {
                // Underline only the word, not the space after it, or a link at the end of a
                // sentence trails a stray rule into the gap.
                const ImVec2 min = ImGui::GetItemRectMin();
                const ImVec2 max = ImGui::GetItemRectMax();
                const float underline = max.y - ImGui::GetStyle().FramePadding.y * 0.5f;
                const float inked = ImGui::CalcTextSize(trimRight(drawn).c_str()).x;
                ImGui::GetWindowDrawList()->AddLine({min.x, underline}, {min.x + inked, underline},
                                                    color, 1.0f);
                if (ImGui::IsItemHovered()) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    tooltip("%s", span.target.c_str());
                }
                if (ImGui::IsItemClicked()) {
                    clicked = span.target;
                }
            }
            lineWidth += advance;
            firstOnLine = false;
        }
        ImGui::PopFont();
    }
    if (firstOnLine) {
        ImGui::NewLine(); // nothing was drawn; keep the cursor moving
    }
    return clicked;
}

} // namespace

void helpOpen(std::string_view documentId) {
    if (g_activePanel != nullptr) {
        g_activePanel->open(documentId);
    }
}

void helpMark(std::string_view documentId) {
    const float side = kit::metrics().valueAction;
    kit::sameLineRight(side);
    if (kit::iconButton("Help", kit::icon::kHelp, "Help", session::Gate::ok(), palette().textMuted)) {
        helpOpen(documentId);
    }
}

HelpPanel::HelpPanel() = default;

HelpPanel::~HelpPanel() {
    if (g_activePanel == this) {
        g_activePanel = nullptr;
    }
}

void HelpPanel::registerPanelFeatures() {
    // §5 says to extend the panel registry rather than duplicate it, so the panel rows are derived
    // from it here. docs/help/features.json supplies only an id and a Help topic for each; the
    // name, the summary and the region come from the registry that already owns them, which means
    // adding a panel there makes it visible to Help, to search and to the AI with no second edit.
    for (const EditorPanel& panel : editorPanels()) {
        help::HelpFeature feature;
        feature.id = "panel." + help::slugify(panel.id);
        feature.name = std::string(panel.label);
        feature.kind = help::FeatureKind::Panel;
        feature.summary = std::string(panel.hint);
        feature.menuPath = "View > " + std::string(panel.label);
        feature.availability = "docked " + american(dockRegionName(panel.region));
        db_.addFeature(std::move(feature));
    }
}

void HelpPanel::ensureLoaded() {
    if (loaded_) {
        return;
    }
    loaded_ = true;

    // Derived rows first, authored rows second. features.hpp documents that order and the merge
    // rule depends on it: the authored file is what adds a documentId to a panel row, and the
    // derived row is what supplies the name, the description and the region. Loading the file
    // first made the derived row the later one and silently discarded anything authored.
    registerPanelFeatures();

    std::filesystem::path exe;
    if (const char* base = SDL_GetBasePath(); base != nullptr) {
        exe = std::filesystem::path(base) / "avgen";
    }
    const auto dirs = help::HelpDatabase::searchDirs(exe);
    const help::HelpLoadReport report = db_.loadFirstAvailable(dirs);

    if (report.documents == 0) {
        // Loud, because this is the failure that looks exactly like "nobody wrote any Help". The
        // panel itself lists the directories it tried; this is for whoever reads the log.
        log::warn("help: no content found; looked in {} director(y/ies)", report.searched.size());
        for (const auto& dir : report.searched) {
            log::warn("help:   {}", dir.string());
        }
    } else {
        log::info("help: {} topic(s), {} feature(s), {} shortcut(s) from {}", report.documents,
                  db_.featureTable().features().size(), report.shortcuts, report.loadedFrom.string());
    }
    for (const std::string& error : report.errors) {
        log::warn("help: {}", error);
    }
    if (std::getenv("AVGEN_HELP_SELFTEST") != nullptr && !db_.empty()) {
        selfTestStep_ = 0;
    }
}

void HelpPanel::open(std::string_view documentId) {
    ensureLoaded();
    if (openFlag != nullptr) {
        *openFlag = true;
    }
    if (db_.get(documentId) != nullptr) {
        navigate(documentId);
        return;
    }
    // §34 in miniature: rather than showing a blank page for a topic that does not exist, say so
    // and search for it, so a stale contextual link degrades into a useful result list.
    status_ = "That topic is not there. These are the closest.";
    const std::size_t n = std::min(documentId.size(), sizeof(search_) - 1);
    if (n > 0) { // data() of a default-constructed string_view is null, and copy_n would still read it
        std::copy_n(documentId.data(), n, search_);
    }
    search_[n] = '\0';
    runSearch();
    navigate({});
    listShown_ = true;
}

void HelpPanel::navigate(std::string_view documentId, bool recordHistory) {
    current_ = std::string(documentId);
    listShown_ = false;
    if (recordHistory) {
        history_.resize(historyPos_);
        history_.push_back(current_);
        // Capped: a long session -- or the self-test, which visits every topic -- would otherwise
        // grow this for ever. Dropping from the front keeps Back working for the recent past, which
        // is the only part of it anybody uses.
        constexpr std::size_t kMaxHistory = 64;
        if (history_.size() > kMaxHistory) {
            history_.erase(history_.begin(), history_.begin() + static_cast<std::ptrdiff_t>(
                                                                    history_.size() - kMaxHistory));
        }
        historyPos_ = history_.size();
    }
    if (!current_.empty()) {
        std::erase(recent_, current_);
        recent_.insert(recent_.begin(), current_);
        if (recent_.size() > 8) {
            recent_.resize(8);
        }
    }
}

void HelpPanel::goBack() {
    if (historyPos_ <= 1) {
        return;
    }
    --historyPos_;
    listShown_ = false;
    current_ = history_[historyPos_ - 1];
}

void HelpPanel::goForward() {
    if (historyPos_ >= history_.size()) {
        return;
    }
    ++historyPos_;
    listShown_ = false;
    current_ = history_[historyPos_ - 1];
}

void HelpPanel::runSearch() {
    help::SearchOptions options;
    options.limit = 25;
    results_ = db_.search(search_, options);
}

// AVGEN_HELP_SELFTEST=1 -- a scripted walk through the panel, one step per frame.
//
// This exists because of a specific failure this codebase has had seven times: a system that is
// built, tested and wired into nothing. A unit test over HelpDatabase proves the content loads; it
// does not prove the panel draws it. So the self-test navigates to **every** topic in turn, which
// puts every heading, list, table, code block and callout through the real ImGui renderer inside a
// real frame -- where an unbalanced Begin/End or a table with the wrong column count asserts.
//
// What it covers: loading, the category tree, navigation, history, search, the article renderer for
// every block kind in the shipped content, and the contextual `open()` entry point.
//
// What it cannot cover: the mouse hit-test on an inline link. Clicking one needs a real pointer
// over a real item rectangle. The link *targets* are checked instead -- by the validator, which
// reports any that names no topic -- so what is unproven here is ImGui's hit-testing, not the
// links.
void HelpPanel::stepSelfTest() {
    const auto ids = db_.documents();
    const int total = static_cast<int>(ids.size());
    const int step = selfTestStep_;
    if (step > total + 6) {
        selfTestStep_ = -1; // done; stop counting rather than incrementing until it overflows
        return;
    }
    ++selfTestStep_;

    const auto expect = [this](bool condition, const char* what) {
        if (!condition) {
            ++selfTestFailures_;
            log::error("help selftest: {}", what);
        }
    };

    if (step < total) {
        navigate(ids[static_cast<std::size_t>(step)].id);
        expect(db_.get(current_) != nullptr, "navigated to a topic that is not loaded");
        return;
    }

    switch (step - total) {
    case 0: {
        const char* query = "how do i make something glow";
        std::snprintf(search_, sizeof(search_), "%s", query);
        runSearch();
        expect(!results_.empty(), "search for a phrase in the shipped content returned nothing");
        break;
    }
    case 1:
        expect(!results_.empty(), "search results vanished between frames");
        if (!results_.empty()) {
            navigate(results_.front().documentId);
            expect(db_.get(current_) != nullptr, "top search result is not a loaded topic");
        }
        break;
    case 2:
        search_[0] = '\0';
        results_.clear();
        goBack();
        expect(!history_.empty(), "history was emptied by going back");
        break;
    case 3:
        goForward();
        break;
    case 4:
        open("rendering/emission-and-bloom");
        expect(current_ == "rendering/emission-and-bloom", "open() did not navigate to the topic");
        break;
    case 5:
        open("no/such/topic");
        expect(current_.empty(), "open() of a missing topic did not fall back to the home page");
        expect(!status_.empty(), "open() of a missing topic said nothing about it");
        break;
    case 6:
        status_.clear();
        search_[0] = '\0';
        results_.clear();
        navigate({});
        log::info("help selftest: {} topic(s) drawn, {} search, history and contextual step(s); {}",
                  total, 7, selfTestFailures_ == 0 ? "PASS" : "FAIL");
        break;
    default:
        break;
    }
}

void HelpPanel::draw() {
    g_activePanel = this;
    ensureLoaded();
    if (selfTestStep_ >= 0) {
        stepSelfTest();
    }

    drawToolbar();

    if (db_.empty()) {
        kit::cardNote(kit::Tone::Warning, "No help was found. Set AVGEN_HELP_DIR to the folder that holds it. Folders tried:");
        for (const auto& dir : db_.report().searched) {
            bulletWrapped("%s", dir.string().c_str());
        }
        return;
    }

    // The list beside the article where both can be read, one of them at a time where not.
    const float all = ImGui::GetContentRegionAvail().x;
    const bool both = all >= kBothFrom;
    const float sidebar = both ? 224.0f : 0.0f;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f, 0.0f)); // a chosen row's ground reaches past its words
    const bool list = listShown_; // a press in the list turns to its article in the next frame
    if (both || list) {
        if (ImGui::BeginChild("help-sidebar", ImVec2(sidebar, 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding)) {
            const WrapText wrapChildText;
            drawSidebar();
        }
        ImGui::EndChild();
    }
    if (both) {
        ImGui::SameLine(0.0f, 14.0f);
    }
    if (both || !list) {
        if (ImGui::BeginChild("help-article", ImVec2(0.0f, 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding)) {
            const WrapText wrapChildText;
            drawArticle();
        }
        ImGui::EndChild();
    }
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

void HelpPanel::drawToolbar() {
    const auto when = [](bool can) { return can ? session::Gate::ok() : session::Gate{session::GateState::Disabled, {}, {}}; };
    const ImVec2 size(kit::metrics().valueAction, ImGui::GetFrameHeight());
    if (ImGui::GetContentRegionAvail().x < kBothFrom) {
        if (kit::iconButton("Topics", kit::icon::kList, "Topics", session::Gate::ok(), listShown_ ? palette().accent : 0, size)) {
            listShown_ = !listShown_;
        }
        ImGui::SameLine();
    }
    if (kit::iconButton("Back", kit::icon::kBack, "Back", when(historyPos_ > 1), 0, size)) {
        goBack();
    }
    ImGui::SameLine();
    if (kit::iconButton("Forward", kit::icon::kForward, "Forward", when(historyPos_ < history_.size()), 0, size)) {
        goForward();
    }
    ImGui::SameLine();
    if (kit::iconButton("Home", kit::icon::kHome, "Home", session::Gate::ok(), 0, size)) {
        navigate({});
        status_.clear();
    }
    ImGui::SameLine();
    const bool searching = search_[0] != '\0';
    if (kit::searchBox("##help-search", "Search the help", search_, sizeof(search_), -(size.x + ImGui::GetStyle().ItemSpacing.x))) {
        runSearch();
        status_.clear();
        listShown_ = true; // what was found is in the list
    }
    if (ImGui::IsItemFocused() && ImGui::IsKeyPressed(ImGuiKey_Enter) && !results_.empty()) {
        navigate(results_.front().documentId); // Enter opens the best match (§49: usable without a mouse)
    }
    ImGui::SameLine();
    if (kit::iconButton("Clear", kit::icon::kClose, "Clear", when(searching), 0, size)) {
        search_[0] = '\0';
        results_.clear();
    }

    if (!status_.empty()) {
        kit::cardNote(kit::Tone::Muted, status_);
    }
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
}

void HelpPanel::drawSidebar() {
    if (search_[0] != '\0') {
        drawSearchResults();
        return;
    }

    for (const HelpSidebarGroup& group : helpSidebarGroups(db_, recent_)) {
        // The group's own scope, so one document drawn in two lists is two distinct ids. Pushed
        // around the header as well as the rows: a header is an item with an id too, and two
        // headers that ever shared a label would collide for the same reason the rows did.
        ImGui::PushID(group.scope.c_str());
        const ImGuiTreeNodeFlags flags = group.defaultOpen ? ImGuiTreeNodeFlags_DefaultOpen : 0;
        if (kit::sectionBar(group.title.c_str(), flags)) {
            bool first = true;
            for (const help::HelpDocument* doc : group.documents) {
                if (kit::listRow(doc->id.c_str(), {.name = doc->title, .chosen = doc->id == current_, .first = first,
                                                   .tooltip = doc->summary.empty() ? nullptr : doc->summary.c_str(),
                                                   .tone = statusTone(doc->status)}) == kit::kRowPressed) {
                    navigate(doc->id);
                }
                first = false;
            }
            ImGui::Dummy(ImVec2(0.0f, 2.0f));
        }
        ImGui::PopID();
    }
}

void HelpPanel::drawSearchResults() {
    kit::muted(results_.empty() ? std::string("Nothing found") : std::to_string(results_.size()) + " found");
    for (const help::SearchResult& result : results_) {
        ImGui::PushID(result.documentId.c_str());
        // §7: results say which terms matched, so a result never appears by magic.
        std::string about = result.excerpt;
        for (std::size_t i = 0; i < result.matchedTerms.size(); ++i) {
            about += (i == 0 ? (about.empty() ? "Found: " : "\n\nFound: ") : ", ") + result.matchedTerms[i];
        }
        if (kit::listRow("result", {.name = result.title, .chosen = result.documentId == current_, .tooltip = about.empty() ? nullptr : about.c_str(),
                                    .tone = statusTone(result.status)}) == kit::kRowPressed) {
            navigate(result.documentId);
        }
        kit::caption(result.category + (result.summary.empty() ? std::string() : ". " + result.summary), true);
        ImGui::Dummy(ImVec2(0.0f, 2.0f));
        ImGui::PopID();
    }
}

void HelpPanel::drawArticle() {
    if (current_.empty()) {
        kit::title("AV Gen Help");
        ImGui::Dummy(ImVec2(0.0f, 2.0f));
        bool first = true;
        for (const char* id : {"start/welcome", "start/how-it-works", "start/interface",
                               "modulation/recipes", "troubleshooting/index"}) {
            if (const help::HelpDocument* doc = db_.get(id); doc != nullptr) {
                ImGui::PushID(doc->id.c_str());
                if (kit::listRow("start", {.name = doc->title, .first = first}) == kit::kRowPressed) {
                    navigate(doc->id);
                }
                kit::caption(doc->summary, true);
                ImGui::Dummy(ImVec2(0.0f, 2.0f));
                ImGui::PopID();
                first = false;
            }
        }
        kit::gap(kit::Gap::Group);
        drawShortcutTable();
        return;
    }

    const help::HelpDocument* doc = db_.get(current_);
    if (doc == nullptr) {
        kit::cardNote(kit::Tone::Warning, "This topic is not there.");
        return;
    }
    drawDocument(*doc);
}

void HelpPanel::drawShortcutTable() {
    const auto shortcuts = db_.featureTable().shortcuts();
    if (shortcuts.empty()) {
        return;
    }
    kit::strong("Keyboard");
    if (ImGui::BeginTable("help-shortcuts", 2, ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("keys", ImGuiTableColumnFlags_WidthFixed, 120.0f);
        ImGui::TableSetupColumn("does");
        for (const help::HelpShortcut& shortcut : shortcuts) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            kit::monoText(shortcut.keys);
            ImGui::TableNextColumn();
            kit::muted(shortcut.description, true);
        }
        ImGui::EndTable();
    }
    if (const help::HelpDocument* doc = db_.get("reference/keyboard-shortcuts"); doc != nullptr) {
        if (kit::button("All shortcuts")) {
            navigate(doc->id);
        }
    }
}

void HelpPanel::drawDocument(const help::HelpDocument& doc) {
    kit::title(doc.title);
    // §33: a topic can be quoted in a bug report or handed to the assistant.
    kit::sameLineRight(kit::metrics().valueAction);
    if (kit::iconButton("Copy topic id", kit::icon::kCopy, "Copy this topic's name", session::Gate::ok(), palette().textMuted)) {
        ImGui::SetClipboardText(doc.id.c_str());
        status_ = "Copied " + doc.id;
    }
    kit::caption(doc.category);
    if (doc.status != help::HelpStatus::Stable) {
        kit::cardNote(kit::Tone::Warning, doc.status == help::HelpStatus::Partial ? "Not everything about this is written yet."
                                                                                 : "Nothing about this is written yet.");
    }
    if (!doc.summary.empty()) {
        kit::muted(doc.summary, true);
    }
    ImGui::Dummy(ImVec2(0.0f, 4.0f));

    std::string followed;
    // Three wrap widths in this function, all of them "the space available, less something", and
    // all of them therefore one narrow panel away from going negative -- which ImGui reads as "do
    // not wrap", the opposite of what each one is for. `wrapWidthFor` is where that floor lives,
    // with the test.
    const float wrap = wrapWidthFor(ImGui::GetContentRegionAvail().x, 8.0f, 120.0f);
    int blockId = 0;

    for (const help::HelpBlock& block : doc.body) {
        ImGui::PushID(blockId++);
        switch (block.kind) {
        case help::BlockKind::Heading: {
            ImGui::Dummy(ImVec2(0.0f, 4.0f));
            const kit::StrongScope strong;
            ImGui::TextWrapped("%s", block.text.c_str());
            break;
        }
        case help::BlockKind::Paragraph: {
            const std::string clicked = drawSpans(block.spans, wrap);
            if (!clicked.empty()) {
                followed = clicked;
            }
            ImGui::Spacing();
            break;
        }
        case help::BlockKind::Bullet:
        case help::BlockKind::Numbered: {
            const float indent = ImGui::GetStyle().IndentSpacing * (1.0f + static_cast<float>(block.level));
            ImGui::Indent(indent);
            ImGui::Bullet();
            ImGui::SameLine(0.0f, 0.0f);
            const std::string clicked = drawSpans(block.spans, wrapWidthFor(wrap, indent + 20.0f, 80.0f));
            if (!clicked.empty()) {
                followed = clicked;
            }
            ImGui::Unindent(indent);
            break;
        }
        case help::BlockKind::Code: {
            ImGui::PushStyleColor(ImGuiCol_ChildBg, palette().ground);
            const kit::MonoScope mono;
            const float lines = 1.0f + static_cast<float>(std::count(block.text.begin(), block.text.end(), '\n'));
            const ImVec2 size(0.0f, lines * ImGui::GetTextLineHeightWithSpacing() +
                                        ImGui::GetStyle().FramePadding.y * 2.0f);
            // Wide code scrolls inside its own box rather than widening the article.
            if (ImGui::BeginChild("code", size, ImGuiChildFlags_Borders,
                                  ImGuiWindowFlags_HorizontalScrollbar)) {
                ImGui::TextUnformatted(block.text.c_str());
            }
            ImGui::EndChild();
            ImGui::PopStyleColor();
            ImGui::Spacing();
            break;
        }
        case help::BlockKind::Table: {
            if (block.rows.empty()) {
                break;
            }
            // Bounded at both ends. ImGui asserts above 511 columns and, in a release build where
            // the assert is compiled out, indexes past its own column array -- and content can come
            // from any directory AVGEN_HELP_DIR points at.
            const int columns = static_cast<int>(std::min<std::size_t>(block.rows.front().cells.size(), 32));
            if (columns <= 0) {
                break;
            }
            if (ImGui::BeginTable("t", columns,
                                  ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders |
                                      ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_Resizable)) {
                for (std::size_t r = 0; r < block.rows.size(); ++r) {
                    ImGui::TableNextRow(r == 0 ? ImGuiTableRowFlags_Headers : 0);
                    // Clamped to the column count the header declared. A row with more cells than
                    // the header is a typo in a markdown table, and ImGui asserts on the extra
                    // TableNextColumn -- a content edit must not be able to abort the editor.
                    const std::size_t cells = std::min(block.rows[r].cells.size(),
                                                       static_cast<std::size_t>(columns));
                    for (std::size_t c = 0; c < cells; ++c) {
                        const std::vector<help::InlineSpan>& cell = block.rows[r].cells[c];
                        ImGui::TableNextColumn();
                        const float cellWrap = wrapWidthFor(ImGui::GetContentRegionAvail().x, 0.0f, 40.0f);
                        const std::string clicked = drawSpans(cell, cellWrap);
                        if (!clicked.empty()) {
                            followed = clicked;
                        }
                    }
                }
                ImGui::EndTable();
            }
            ImGui::Spacing();
            break;
        }
        case help::BlockKind::Callout: {
            const bool warns = block.callout == help::CalloutKind::Warning;
            const ImU32 accent = warns ? palette().warning : block.callout == help::CalloutKind::Tip ? palette().success : palette().textMuted;
            ImGui::PushStyleColor(ImGuiCol_Text, accent);
            ImGui::TextUnformatted(warns ? kit::icon::kWarning : block.callout == help::CalloutKind::Tip ? kit::icon::kSuccess : kit::icon::kInfo);
            ImGui::PopStyleColor();
            ImGui::SameLine();
            const std::string clicked = drawSpans(block.spans, wrapWidthFor(wrap, 24.0f, 80.0f));
            if (!clicked.empty()) {
                followed = clicked;
            }
            ImGui::Spacing();
            break;
        }
        case help::BlockKind::Image: {
            // §31: images are in the content model and no screenshots ship. A topic that names one
            // says so rather than drawing a placeholder that could be mistaken for the real thing.
            kit::muted("Picture: " + block.text);
            break;
        }
        case help::BlockKind::Rule:
            ImGui::Separator();
            break;
        }
        ImGui::PopID();
    }

    // Related topics (§28), in both directions.
    const std::vector<const help::HelpDocument*> related = db_.related(doc.id);
    if (!related.empty()) {
        kit::gap(kit::Gap::Group);
        kit::strong("Related");
        bool first = true;
        for (const help::HelpDocument* other : related) {
            if (kit::listRow(other->id.c_str(), {.name = other->title, .first = first,
                                                 .tooltip = other->summary.empty() ? nullptr : other->summary.c_str()}) == kit::kRowPressed) {
                followed = other->id;
            }
            first = false;
        }
    }

    if (!followed.empty()) {
        navigate(followed);
    }
}

} // namespace avgen::ui
