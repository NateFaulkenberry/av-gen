#include "ui/workspace/notes_panel.hpp"

#include "core/log.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/image_cache.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/theme.hpp"
#include "ui/workspace/notes_viewer_logic.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>

namespace avgen::ui::workspace {

namespace {

void muted(const std::string& text, bool wrap = false) {
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    if (wrap) {
        ImGui::PushTextWrapPos(0.0f);
    }
    ImGui::TextUnformatted(text.c_str());
    if (wrap) {
        ImGui::PopTextWrapPos();
    }
    ImGui::PopStyleColor();
}

void copyText(std::array<char, 1024>& dst, const std::string& src) {
    std::snprintf(dst.data(), dst.size(), "%s", src.c_str());
}

std::string kindTitle(const NoteDraft& d, bool viewport) {
    const char* what = d.kind == "pin" ? "Pin" : d.kind == "region" ? "Box" : "Time note";
    std::string where = viewport ? "on the viewport" : "on the result";
    if (d.kind == "time") {
        where.clear();
    }
    std::string out = what;
    if (!where.empty()) {
        out += " " + where;
    }
    if (d.time) {
        out += fmt::format(" at {:.1f} s", *d.time);
    }
    return out;
}

} // namespace

void NotesController::reset() {
    compose_.reset();
    result_ = ResultView{};
    selected_.clear();
    editing_.clear();
    pickAsked_ = false;
    viewportTool_.active = false;
    paneTool_.active = false;
    paneOwner_ = 0;
}

void NotesController::update() {
    if (model == nullptr || !compose_ || !compose_->probe.valid() || !compose_->probe.done()) {
        return;
    }
    const api::CallResult& r = compose_->probe.result();
    if (r.success) {
        const std::string node = nodeAtPoint(parseProbeRects(r.result), snapPoint(compose_->draft).x,
                                             snapPoint(compose_->draft).y);
        if (node.empty()) {
            compose_->pickWhy = "No node is under that point in the scene as it is now.";
        } else {
            compose_->draft.node = node;
            compose_->pickWhy.clear();
        }
    } else {
        compose_->pickWhy = r.error ? r.error->message : std::string("The scene could not be asked.");
    }
    compose_->probe = {};
    compose_->pickPending = false;
    finishScript();
}

// ---- composing ---------------------------------------------------------------------------------------------------------

void NotesController::beginCompose(NoteDraft draft, Surface surface, ImVec2 at, const ResultView* target) {
    Compose c;
    c.draft = std::move(draft);
    c.surface = surface;
    c.at = at;
    c.target = target != nullptr ? *target : result_;
    compose_ = std::move(c);
    if (compose_->draft.kind == "time") {
        return;
    }
    if (surface == Surface::Viewport) {
        if (host.pickViewport) {
            const NotePoint pt = snapPoint(compose_->draft);
            compose_->pickPending = true;
            pickAsked_ = true;
            host.pickViewport(pt.x, pt.y);
        } else {
            compose_->pickWhy = "The viewport cannot be asked which node is there.";
        }
    } else {
        startResultPick();
    }
}

void NotesController::startResultPick() {
    if (!compose_ || client == nullptr) {
        return;
    }
    const ResultView& target = compose_->target;
    if (!target.time) {
        compose_->pickWhy = "This result does not say which moment it shows, so the note is not snapped.";
        return;
    }
    float aspect = 16.0f / 9.0f;
    if (target.aspect > 0.0) {
        aspect = static_cast<float>(target.aspect);
    } else if (images != nullptr && !target.file.empty()) {
        const kit::ImageCache::Image img = images->get(target.file, target.sha);
        if (img.sourceWidth > 0 && img.sourceHeight > 0) {
            aspect = static_cast<float>(img.sourceWidth) / static_cast<float>(img.sourceHeight);
        }
    }
    compose_->pickPending = true;
    compose_->probe = client->call(session::tool::render_probe,
                                   nlohmann::json{{"time", *target.time}, {"aspect", aspect}, {"limit", 200}});
}

void NotesController::viewportPicked(const std::string& node, bool hit) {
    pickAsked_ = false;
    if (!compose_ || !compose_->pickPending || compose_->surface != Surface::Viewport) {
        return;
    }
    compose_->pickPending = false;
    if (hit && !node.empty()) {
        compose_->draft.node = node;
        compose_->pickWhy.clear();
    } else {
        compose_->pickWhy = "Nothing is under that point.";
    }
    finishScript();
}

bool NotesController::drawCompose(Surface surface) {
    if (!compose_ || model == nullptr || compose_->surface != surface || compose_->script) {
        return false;
    }
    Compose& c = *compose_;
    const ImGuiIO& io = ImGui::GetIO();
    const ImVec2 pos(std::clamp(c.at.x, 8.0f, std::max(8.0f, io.DisplaySize.x - 400.0f)),
                     std::clamp(c.at.y, 8.0f, std::max(8.0f, io.DisplaySize.y - 220.0f)));
    ImGui::SetNextWindowPos(pos, ImGuiCond_Appearing);
    if (c.focus) {
        ImGui::SetNextWindowFocus();
    }
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking;
    bool open = true;
    bool onWindow = false;
    if (ImGui::Begin("New note###notes.compose", &open, flags)) {
        onWindow = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
        muted(kindTitle(c.draft, c.surface == Surface::Viewport));
        if (c.focus) {
            ImGui::SetKeyboardFocusHere();
            c.focus = false;
        }
        ImGui::InputTextMultiline("##note-text", c.text.data(), c.text.size(), ImVec2(380.0f, 64.0f));
        if (c.draft.kind == "time") {
            double from = c.draft.time.value_or(0.0);
            ImGui::SetNextItemWidth(110.0f);
            if (ImGui::InputDouble("from (s)", &from, 0.0, 0.0, "%.2f")) {
                c.draft.time = std::max(0.0, from);
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(110.0f);
            ImGui::InputDouble("to (s)", &c.timeTo, 0.0, 0.0, "%.2f");
            ImGui::SameLine();
            muted("0: a moment");
        } else if (c.pickPending) {
            muted("Looking for the node under it...");
        } else if (!c.draft.node.empty()) {
            ImGui::TextUnformatted("Snapped to");
            ImGui::SameLine();
            {
                kit::StrongScope strong;
                ImGui::TextUnformatted(c.draft.node.c_str());
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Unsnap")) {
                c.draft.node.clear();
                c.pickWhy = "Not snapped to a node.";
            }
        } else {
            muted(c.pickWhy.empty() ? "Not snapped to a node." : c.pickWhy, true);
        }
        const bool hasText = c.text[0] != '\0';
        ImGui::BeginDisabled(!hasText);
        const bool add = ImGui::Button("Add note") ||
                         (hasText && ImGui::IsWindowFocused() && ImGui::IsKeyPressed(ImGuiKey_Enter) &&
                          (io.KeyCtrl || io.KeySuper));
        ImGui::EndDisabled();
        ImGui::SameLine();
        const bool cancel = ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape);
        if (add) {
            NoteDraft d = c.draft;
            d.text = c.text.data();
            if (d.kind == "time" && c.timeTo > d.time.value_or(0.0)) {
                d.timeEnd = c.timeTo;
            }
            selected_ = model->addNote(d, std::chrono::system_clock::now());
            compose_.reset();
        } else if (cancel) {
            compose_.reset();
        }
    }
    ImGui::End();
    if (!open) {
        compose_.reset();
    }
    return onWindow;
}

// ---- the viewport ------------------------------------------------------------------------------------------------------

void NotesController::drawToolbar() {
    if (model == nullptr) {
        return;
    }
    ImGui::SameLine();
    const Palette& p = palette();
    const bool on = viewportTool_.active;
    if (on) {
        ImGui::PushStyleColor(ImGuiCol_Button, p.accent);
        ImGui::PushStyleColor(ImGuiCol_Text, p.ground);
    }
    if (ImGui::SmallButton("Note")) {
        viewportTool_.active = !on;
    }
    if (on) {
        ImGui::PopStyleColor(2);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("The Note tool: click the picture to pin a note, drag to box one. A pin snaps to the node "
                          "under it. Esc cancels.");
    }
    if (on) {
        ImGui::SameLine();
        muted("Click to pin, drag for a box");
    }
}

bool NotesController::drawViewport(const CanvasRect& image) {
    if (model == nullptr || !image.valid()) {
        return false;
    }
    const double t = now();
    const bool tooling = !compose_ && !ImGui::IsAnyItemHovered() && image.hovered;
    if (auto draft = viewportTool_.update(image, tooling, "viewport", t)) {
        const ImVec2 m = ImGui::GetIO().MousePos;
        beginCompose(std::move(*draft), Surface::Viewport, ImVec2(m.x + 12.0f, m.y + 12.0f));
    }
    NotesOverlayOptions o;
    o.time = t;
    o.window = 1.0;
    o.selectedId = selected_;
    o.nodeExists = host.nodeExists;
    o.interactive = !viewportTool_.dragging();
    std::vector<const Note*> mine;
    for (const Note* n : shown()) {
        if (onViewport(*n)) {
            mine.push_back(n);
        }
    }
    const NotesOverlayResult r = drawNotesOverlay(ImGui::GetWindowDrawList(), image, mine, model->notes(), o);
    if (!r.clicked.empty() && !viewportTool_.dragging()) {
        selected_ = r.clicked;
    }
    const bool onCompose = drawCompose(Surface::Viewport);
    return onCompose || !r.hovered.empty() || viewportTool_.dragging();
}

// ---- the list ----------------------------------------------------------------------------------------------------------

std::vector<const Note*> NotesController::shown() const {
    std::vector<const Note*> out;
    if (model == nullptr) {
        return out;
    }
    for (const Note* n : model->notes().live()) {
        if (n->status != "resolved" || showResolved_) {
            out.push_back(n);
        }
    }
    return out;
}

void NotesController::drawRow(const Note& n, float width) {
    const Palette& p = palette();
    const NotesModel& notes = model->notes();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const bool selected = n.id == selected_;
    const bool dim = n.status == "resolved";
    const ImVec2 top = ImGui::GetCursorScreenPos();
    const float lineH = ImGui::GetTextLineHeightWithSpacing();
    const float discR = 10.0f;
    const float textX = top.x + discR * 2.0f + 10.0f;
    const bool editing = editing_ == n.id;

    ImGui::PushID(n.id.c_str());
    // The background is drawn after the row is laid out (its height is known then); reserve a channel under it.
    dl->ChannelsSplit(2);
    dl->ChannelsSetCurrent(1);
    ImGui::BeginGroup();
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    ImGui::SetCursorScreenPos(ImVec2(textX, ImGui::GetCursorScreenPos().y));
    ImGui::PushTextWrapPos(top.x + width - 8.0f);
    if (editing) {
        ImGui::SetNextItemWidth(width - (textX - top.x) - 70.0f);
        ImGui::InputText("##edit", editText_.data(), editText_.size());
        ImGui::SameLine();
        if (ImGui::SmallButton("Save")) {
            model->record(model->notes().setText(n.id, editText_.data()));
            editing_.clear();
        }
    } else {
        ImGui::PushStyleColor(ImGuiCol_Text, dim ? p.textMuted : p.text);
        ImGui::TextUnformatted(n.text.empty() ? "(no words)" : n.text.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::PopTextWrapPos();

    // What it is on: kind, node, moment, where, and what became of it.
    const NodeLink link = nodeLink(n, host.nodeExists);
    ImGui::SetCursorScreenPos(ImVec2(textX, ImGui::GetCursorScreenPos().y));
    {
        std::string meta = fmt::format("{}", kindLabel(n.kind));
        if (const std::string m = momentLabel(n); !m.empty()) {
            meta += " \xc2\xb7 " + m;
        }
        meta += " \xc2\xb7 " + whereLabel(n);
        if (const auto& its = model->log().iterations(); !n.iteration.empty()) {
            for (const Iteration& it : its) {
                if (it.id == n.iteration) {
                    meta += fmt::format(" \xc2\xb7 made on #{}", it.n);
                    break;
                }
            }
        }
        muted(meta);
        ImGui::SameLine();
        if (link == NodeLink::Snapped) {
            ImGui::PushStyleColor(ImGuiCol_Text, p.accent);
            ImGui::TextUnformatted(n.node.c_str());
            ImGui::PopStyleColor();
        } else if (link == NodeLink::Removed) {
            ImGui::PushStyleColor(ImGuiCol_Text, p.warning);
            ImGui::TextUnformatted("node removed");
            ImGui::PopStyleColor();
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("'%s' is no longer in the scene. The note keeps its place and its words.", n.node.c_str());
            }
        } else {
            muted("no node");
        }
        if (n.status == "sent") {
            ImGui::SameLine();
            int sentN = 0;
            for (const Iteration& it : model->log().iterations()) {
                if (it.id == n.sentIn) {
                    sentN = it.n;
                }
            }
            muted(sentN > 0 ? fmt::format("\xc2\xb7 sent with #{}", sentN) : std::string("\xc2\xb7 sent"));
        } else if (n.status == "resolved") {
            ImGui::SameLine();
            muted("\xc2\xb7 resolved");
        }
    }

    // Actions.
    ImGui::SetCursorScreenPos(ImVec2(textX, ImGui::GetCursorScreenPos().y + 2.0f));
    if (n.time) {
        if (ImGui::SmallButton("Go to time") && host.seekTo) {
            host.seekTo(*n.time);
            selected_ = n.id;
        }
        ImGui::SameLine();
    }
    {
        const bool canOpen = link == NodeLink::Snapped && host.openInInspect;
        ImGui::BeginDisabled(!canOpen);
        if (ImGui::SmallButton("Open in Inspect") && canOpen) {
            host.openInInspect(n.node);
            selected_ = n.id;
        }
        ImGui::EndDisabled();
        if (!canOpen && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("%s", link == NodeLink::Removed ? "The node is no longer in the scene."
                                                              : "This note is not snapped to a node.");
        }
        ImGui::SameLine();
    }
    if (link == NodeLink::None) {
        const std::string sel = host.selectedNode ? host.selectedNode() : std::string{};
        ImGui::BeginDisabled(sel.empty());
        if (ImGui::SmallButton("Snap to selected")) {
            model->record(model->notes().snap(n.id, sel));
        }
        ImGui::EndDisabled();
        if (sel.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("Select a node in Inspect first.");
        }
    } else if (ImGui::SmallButton("Unsnap")) {
        model->record(model->notes().unsnap(n.id));
    }
    ImGui::SameLine();
    if (!editing && ImGui::SmallButton("Edit")) {
        editing_ = n.id;
        copyText(editText_, n.text);
    }
    ImGui::SameLine();
    if (n.status == "resolved") {
        if (ImGui::SmallButton("Reopen")) {
            model->record(model->notes().reopen(n.id));
        }
    } else if (ImGui::SmallButton("Resolve")) {
        model->record(model->notes().resolve(n.id));
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Delete")) {
        model->record(model->notes().remove(n.id));
    }
    ImGui::Dummy(ImVec2(0.0f, 4.0f));
    ImGui::EndGroup();
    const ImVec2 bottom = ImGui::GetItemRectMax();
    dl->ChannelsSetCurrent(0);
    const ImVec2 a(top.x, top.y);
    const ImVec2 b(top.x + width, bottom.y);
    if (selected) {
        dl->AddRectFilled(a, b, p.selected, 4.0f);
    }
    dl->AddLine(ImVec2(a.x, b.y), ImVec2(b.x, b.y), p.border);
    const ImU32 fill = n.author == "person" ? p.accent : p.agent;
    const ImVec2 c(top.x + discR + 4.0f, top.y + discR + 6.0f);
    dl->AddCircleFilled(c, discR, dim ? p.control : fill);
    const std::string number = std::to_string(notes.numberOf(n.id));
    const ImVec2 sz = ImGui::CalcTextSize(number.c_str());
    dl->AddText(ImVec2(c.x - sz.x * 0.5f, c.y - sz.y * 0.5f), dim ? p.textMuted : p.ground, number.c_str());
    dl->ChannelsMerge();
    // A click on the row (not on a button) selects it.
    if (ImGui::IsMouseHoveringRect(a, b) && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGui::IsAnyItemHovered()) {
        selected_ = n.id;
    }
    ImGui::PopID();
    (void)lineH;
}

void NotesController::drawSection(float maxHeight) {
    if (model == nullptr || model->store == nullptr || !model->store->session.projectOpen()) {
        return;
    }
    const Palette& p = palette();
    const NotesModel& notes = model->notes();
    const std::size_t openCount = notes.openCount();
    ImGui::AlignTextToFramePadding();
    {
        kit::StrongScope strong;
        ImGui::TextUnformatted("Notes");
    }
    ImGui::SameLine();
    muted(openCount == 0 ? std::string("none open") : fmt::format("{} open", openCount));
    // The buttons, right-aligned on the header line.
    const session::Gate gate = host.revisionGate ? host.revisionGate() : session::Gate::ok();
    const float rightEdge = ImGui::GetWindowContentRegionMax().x;
    ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 8.0f, rightEdge - 330.0f));
    if (ImGui::SmallButton("Time note")) {
        NoteDraft d;
        d.kind = "time";
        d.source = "viewport";
        d.time = now();
        beginCompose(std::move(d), Surface::List, ImGui::GetMousePos());
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("A note on a moment of the timeline, at the playhead.");
    }
    ImGui::SameLine();
    ImGui::Checkbox("Resolved", &showResolved_);
    ImGui::SameLine();
    {
        ImGui::BeginDisabled(!gate.enabled());
        ImGui::PushStyleColor(ImGuiCol_Button, p.accent);
        ImGui::PushStyleColor(ImGuiCol_Text, p.ground);
        if (ImGui::SmallButton("Request revision") && host.requestRevision) {
            host.requestRevision();
        }
        ImGui::PopStyleColor(2);
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("%s", gate.enabled() ? "Start the next iteration with the open notes in its briefing. What "
                                                    "you typed in the message box goes with it."
                                                  : gate.reason.c_str());
        }
    }
    // What the last iteration addressed.
    for (const CreateModel::Addressed& a : model->addressed()) {
        ImGui::PushID(a.iteration.c_str());
        ImGui::PushStyleColor(ImGuiCol_Text, p.success);
        ImGui::TextUnformatted(fmt::format("Iteration #{} was sent {} note{}.", a.n, a.notes.size(),
                                           a.notes.size() == 1 ? "" : "s")
                                   .c_str());
        ImGui::PopStyleColor();
        ImGui::SameLine();
        if (ImGui::SmallButton(a.notes.size() == 1 ? "Resolve it" : "Resolve them")) {
            model->record(model->notes().resolveSentWith(a.iteration));
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Keep open")) {
            model->record(model->notes().reopenSentWith(a.iteration));
        }
        ImGui::PopID();
    }
    (void)drawCompose(Surface::List);
    const std::vector<const Note*> rows = shown();
    if (rows.empty()) {
        muted(openCount == 0 && notes.all().empty()
                  ? "Pin a note on the viewport (the Note tool in Inspect) or on a result image, then Request revision."
                  : "Nothing to show.",
              true);
        ImGui::Separator();
        return;
    }
    const float width = ImGui::GetContentRegionAvail().x;
    const float height = std::min(maxHeight, 48.0f + 66.0f * static_cast<float>(rows.size()));
    if (ImGui::BeginChild("notes-list", ImVec2(0.0f, height), ImGuiChildFlags_None)) {
        for (const Note* n : rows) {
            drawRow(*n, width - 4.0f);
        }
    }
    ImGui::EndChild();
    ImGui::Separator();
}

// ---- results ---------------------------------------------------------------------------------------------------------

void NotesController::drawMarks(ImDrawList* list, const CanvasRect& picture, const std::string& job) {
    if (model == nullptr || list == nullptr) {
        return;
    }
    std::vector<const Note*> mine;
    for (const Note* n : shown()) {
        if (onResult(*n, job)) {
            mine.push_back(n);
        }
    }
    if (mine.empty()) {
        return;
    }
    NotesOverlayOptions o;
    o.window = 1e12;
    o.interactive = false;
    o.pinRadius = 6.0f;
    o.nodeExists = host.nodeExists;
    (void)drawNotesOverlay(list, picture, mine, model->notes(), o);
}

NotesController::ResultView NotesController::viewFor(const ResultCard& card) {
    ResultView v;
    v.open = true;
    v.job = card.job;
    v.file = card.image;
    v.sha = card.imageHash;
    v.title = card.title;
    v.current = card.current;
    // The moment the picture shows, from its manifest (the engine wrote it: `request.start`).
    if (!card.manifest.empty()) {
        std::ifstream in(card.manifest);
        const nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
        v.time = momentFromManifest(doc, std::nullopt);
    }
    return v;
}

void NotesController::openResult(const ResultCard& card) {
    result_ = viewFor(card);
    resultTool_.active = true;
    compose_.reset();
}

// ---- the result viewer ------------------------------------------------------------------------------------------------

void NotesController::drawViewerToolbar() {
    const bool on = paneTool_.active;
    if (on) {
        ImGui::PushStyleColor(ImGuiCol_Button, palette().accent);
        ImGui::PushStyleColor(ImGuiCol_Text, palette().ground);
    }
    if (ImGui::Button("Note")) {
        paneTool_.active = !on;
        paneOwner_ = 0;
    }
    if (on) {
        ImGui::PopStyleColor(2);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Click a picture to pin a note, drag to box one. Notes stay on the picture's own detail through "
                          "zoom, pan, wipe and side by side.");
    }
}

void NotesController::drawViewerPane(ImDrawList& dl, const ViewerPane& pane) {
    if (model == nullptr || pane.card == nullptr || !pane.ready) {
        return;
    }
    const ResultCard& card = *pane.card;
    const CanvasRect rect{pane.image.x, pane.image.y, pane.image.w, pane.image.h, false};
    const ImVec2 m = ImGui::GetIO().MousePos;
    // The tool: a gesture belongs to the pane it started on, so the other pane's call leaves it alone.
    if (paneTool_.active && (paneOwner_ == 0 || paneOwner_ == pane.role)) {
        const bool over = !compose_ && ImGui::IsWindowHovered() && pointerOnPicture(pane.pane, pane.image, m.x, m.y);
        ResultView target = viewFor(card);
        if (pane.sourceWidth > 0 && pane.sourceHeight > 0) {
            target.aspect = static_cast<double>(pane.sourceWidth) / static_cast<double>(pane.sourceHeight);
        }
        if (auto draft = paneTool_.update(rect, over, "result", target.time)) {
            // The release may be off the picture's visible part; the draft is clamped to the picture.
            draft->outputJob = target.job;
            draft->outputFile = target.file;
            draft->outputSha = target.sha;
            draft->outputCurrent = target.current;
            beginCompose(std::move(*draft), Surface::Pane, ImVec2(m.x + 12.0f, m.y + 12.0f), &target);
        }
        paneOwner_ = paneTool_.dragging() ? pane.role : char(0);
    }
    std::vector<const Note*> mine;
    for (const Note* n : shown()) {
        if (onResult(*n, card.job)) {
            mine.push_back(n);
        }
    }
    NotesOverlayOptions o;
    o.window = 1e12;
    o.selectedId = selected_;
    o.nodeExists = host.nodeExists;
    o.interactive = !paneTool_.dragging() && !compose_ && ImGui::IsWindowHovered();
    o.visibleX = pane.pane.x;
    o.visibleY = pane.pane.y;
    o.visibleW = pane.pane.w;
    o.visibleH = pane.pane.h;
    const NotesOverlayResult r = drawNotesOverlay(&dl, rect, mine, model->notes(), o);
    if (!r.clicked.empty() && !paneTool_.dragging()) {
        selected_ = r.clicked;
    }
}

void NotesController::drawViewerCompose() {
    (void)drawCompose(Surface::Pane);
}

void NotesController::drawResultWindow() {
    if (!result_.open || model == nullptr) {
        return;
    }
    ImGui::SetNextWindowSize(ImVec2(760.0f, 560.0f), ImGuiCond_Appearing);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking;
    bool open = true;
    if (ImGui::Begin(fmt::format("Notes on {}###notes.result", result_.title).c_str(), &open, flags)) {
        const Palette& p = palette();
        muted(result_.time ? fmt::format("This picture shows {:.1f} s.{}", *result_.time,
                                         result_.current ? "" : " It was made from an earlier state of the scene: a note is "
                                                                "snapped from the scene as it is now.")
                           : std::string("This result does not say which moment it shows: notes on it are not snapped."),
              true);
        muted("Click to pin a note, drag to box one.");
        const ImVec2 avail = ImGui::GetContentRegionAvail();
        float w = std::max(120.0f, avail.x);
        float h = w * 9.0f / 16.0f;
        kit::ImageCache::Image img;
        if (images != nullptr && !result_.file.empty()) {
            img = images->get(result_.file, result_.sha);
            if (img.ready() && img.sourceWidth > 0 && img.sourceHeight > 0) {
                h = w * static_cast<float>(img.sourceHeight) / static_cast<float>(img.sourceWidth);
            }
        }
        if (h > avail.y - 8.0f) {
            h = std::max(90.0f, avail.y - 8.0f);
            if (img.ready() && img.sourceHeight > 0) {
                w = h * static_cast<float>(img.sourceWidth) / static_cast<float>(img.sourceHeight);
            }
        }
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::InvisibleButton("##picture", ImVec2(w, h));
        const bool hovered = ImGui::IsItemHovered() && !compose_;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(at, ImVec2(at.x + w, at.y + h), p.ground);
        if (img.ready()) {
            dl->AddImage(static_cast<ImTextureID>(img.texture), at, ImVec2(at.x + w, at.y + h), ImVec2(img.u0, img.v0),
                         ImVec2(img.u1, img.v1));
        } else {
            muted(img.error.empty() ? "Loading the picture..." : img.error);
        }
        const CanvasRect rect{at.x, at.y, w, h, hovered};
        if (auto draft = resultTool_.update(rect, hovered, "result", result_.time)) {
            draft->outputJob = result_.job;
            draft->outputFile = result_.file;
            draft->outputSha = result_.sha;
            draft->outputCurrent = result_.current;
            const ImVec2 m = ImGui::GetIO().MousePos;
            beginCompose(std::move(*draft), Surface::Result, ImVec2(m.x + 12.0f, m.y + 12.0f));
        }
        std::vector<const Note*> mine;
        for (const Note* n : shown()) {
            if (onResult(*n, result_.job)) {
                mine.push_back(n);
            }
        }
        NotesOverlayOptions o;
        o.window = 1e12;
        o.selectedId = selected_;
        o.nodeExists = host.nodeExists;
        o.interactive = !resultTool_.dragging();
        const NotesOverlayResult r = drawNotesOverlay(dl, rect, mine, model->notes(), o);
        if (!r.clicked.empty()) {
            selected_ = r.clicked;
        }
        (void)drawCompose(Surface::Result);
    }
    ImGui::End();
    if (!open) {
        result_ = ResultView{};
        resultTool_.active = false;
        compose_.reset();
    }
}

void NotesController::finishScript() {
    if (!compose_ || !compose_->script || compose_->pickPending || model == nullptr) {
        return;
    }
    NoteDraft d = compose_->draft;
    d.text = compose_->scriptText;
    const std::string id = model->addNote(d, std::chrono::system_clock::now());
    log::info("notes: scripted {} added as #{} ({}), node {}", d.kind, model->notes().numberOf(id), id,
              d.node.empty() ? std::string("none (") + compose_->pickWhy + ")" : "'" + d.node + "'");
    selected_ = id;
    compose_.reset();
}

void NotesController::scriptGesture(double x0, double y0, double x1, double y1, const std::string& text, bool onResult) {
    if (model == nullptr) {
        return;
    }
    NoteDraft d = draftFromGesture(x0, y0, x1, y1, 0.01, onResult ? "result" : "viewport",
                                   onResult ? result_.time : std::optional<double>(now()));
    if (onResult) {
        d.outputJob = result_.job;
        d.outputFile = result_.file;
        d.outputSha = result_.sha;
        d.outputCurrent = result_.current;
    }
    beginCompose(std::move(d), onResult ? Surface::Result : Surface::Viewport, ImVec2(0, 0));
    if (compose_) {
        compose_->script = true;
        compose_->scriptText = text;
        finishScript(); // nothing to wait for when the pick could not start
    }
}

void NotesController::scriptPaneGesture(const ResultCard& card, double x0, double y0, double x1, double y1,
                                        const std::string& text) {
    if (model == nullptr) {
        return;
    }
    const ResultView target = viewFor(card);
    NoteDraft d = draftFromGesture(x0, y0, x1, y1, 0.01, "result", target.time);
    d.outputJob = target.job;
    d.outputFile = target.file;
    d.outputSha = target.sha;
    d.outputCurrent = target.current;
    beginCompose(std::move(d), Surface::Pane, ImVec2(0, 0), &target);
    if (compose_) {
        compose_->script = true;
        compose_->scriptText = text;
        finishScript();
    }
}

std::string NotesController::scriptTimeNote(double seconds, const std::string& text) {
    NoteDraft d;
    d.kind = "time";
    d.time = seconds >= 0.0 ? seconds : now();
    d.text = text;
    return model != nullptr ? model->addNote(d, std::chrono::system_clock::now()) : std::string{};
}

} // namespace avgen::ui::workspace
