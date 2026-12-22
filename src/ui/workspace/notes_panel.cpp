#include "ui/workspace/notes_panel.hpp"

#include "core/log.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/image_cache.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/theme.hpp"
#include "ui/workspace/notes_viewer_logic.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <utility>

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

template <std::size_t N>
void copyText(std::array<char, N>& dst, const std::string& src) {
    std::snprintf(dst.data(), dst.size(), "%s", src.c_str());
}

ViewRect viewRectOf(const CanvasRect& r) { return ViewRect{r.x, r.y, r.width, r.height}; }

// The field's width; its height is the words' line and one status line.
constexpr float kFieldWidth = 330.0f;

} // namespace

void NotesController::reset() {
    composer_ = InlineComposer{};
    field_.reset();
    lateSnaps_.clear();
    viewportPickFor_.clear();
    selected_.clear();
    editing_.clear();
    pickAsked_ = false;
    viewportTool_.active = false;
    paneOwner_ = 0;
    paneRects_.clear();
}

bool NotesController::snapPending() const {
    return (field_ && field_->pickPending) || !lateSnaps_.empty() || !viewportPickFor_.empty();
}

void NotesController::update() {
    if (model == nullptr) {
        return;
    }
    // The open field's question.
    if (field_ && field_->probe.valid() && field_->probe.done()) {
        const api::CallResult& r = field_->probe.result();
        NoteDraft& d = composer_.draft();
        if (r.success) {
            const std::string node = nodeAtPoint(parseProbeRects(r.result), snapPoint(d).x, snapPoint(d).y);
            if (node.empty()) {
                field_->pickWhy = "No node is under that point in the scene as it is now.";
            } else {
                d.node = node;
                field_->pickWhy.clear();
            }
        } else {
            field_->pickWhy = r.error ? r.error->message : std::string("The scene could not be asked.");
        }
        field_->probe = {};
        field_->pickPending = false;
    }
    // Answers for notes already added: a snap record when the note still wants one.
    for (auto it = lateSnaps_.begin(); it != lateSnaps_.end();) {
        if (!it->probe.valid() || !it->probe.done()) {
            ++it;
            continue;
        }
        const api::CallResult& r = it->probe.result();
        const std::string node = r.success ? nodeAtPoint(parseProbeRects(r.result), it->point.x, it->point.y) : "";
        if (const auto snap = lateSnap(model->notes().find(it->noteId), node)) {
            model->record(model->notes().snap(it->noteId, *snap));
            log::info("notes: #{} snapped to '{}'", model->notes().numberOf(it->noteId), *snap);
        } else {
            log::info("notes: #{} is not snapped ({})", model->notes().numberOf(it->noteId),
                      r.success ? std::string("no node under it") : std::string("the scene could not be asked"));
        }
        it = lateSnaps_.erase(it);
    }
}

// ---- the field ---------------------------------------------------------------------------------------------------------

void NotesController::beginField(NoteDraft draft, Surface surface, const ResultView* target) {
    Field next;
    next.surface = surface;
    if (target != nullptr) {
        next.target = *target;
    }
    ComposeOutcome before = composer_.begin(std::move(draft));
    if (field_) {
        apply(before, *field_);
    }
    field_ = std::move(next);
    startPick();
}

void NotesController::beginEdit(const Note& note, Surface surface) {
    ComposeOutcome before = composer_.beginEdit(note);
    if (field_) {
        apply(before, *field_);
    }
    field_ = Field{};
    field_->surface = surface;
    copyText(field_->text, note.text);
    composer_.setText(note.text);
    selected_ = note.id;
}

void NotesController::finishField(ComposeEnd how) {
    if (!field_) {
        return;
    }
    composer_.setText(field_->text.data());
    if (composer_.draft().kind == "time" && field_->timeTo > composer_.draft().time.value_or(0.0)) {
        composer_.draft().timeEnd = field_->timeTo;
    }
    const ComposeOutcome out = composer_.finish(how);
    Field done = std::move(*field_);
    field_.reset();
    apply(out, done);
}

void NotesController::apply(const ComposeOutcome& out, Field& field) {
    if (model == nullptr) {
        return;
    }
    switch (out.kind) {
    case ComposeOutcome::Kind::Add: {
        const std::string id = model->addNote(out.draft, std::chrono::system_clock::now());
        selected_ = id;
        const int number = model->notes().numberOf(id);
        if (field.pickPending) {
            // The node is still being found: the answer becomes a snap on the note (ADR-2650: adding never waits).
            if (field.probe.valid()) {
                lateSnaps_.push_back(LateSnap{id, std::move(field.probe), snapPoint(out.draft)});
            } else if (field.surface == Surface::Viewport) {
                viewportPickFor_ = id;
            }
        }
        log::info("notes: {} added as #{} ({}){}", out.draft.kind, number, id,
                  !out.draft.node.empty() ? fmt::format(", node '{}'", out.draft.node)
                  : field.pickPending      ? std::string(", its node is still being found")
                  : out.draft.kind == "time" ? std::string()
                                             : fmt::format(", no node ({})", field.pickWhy));
        break;
    }
    case ComposeOutcome::Kind::Edit:
        model->record(model->notes().setText(out.editId, out.text));
        break;
    case ComposeOutcome::Kind::Drop:
    case ComposeOutcome::Kind::None:
        break;
    }
}

void NotesController::startPick() {
    if (!field_ || composer_.draft().kind == "time") {
        return;
    }
    Field& f = *field_;
    if (f.surface == Surface::Viewport) {
        if (host.pickViewport) {
            const NotePoint pt = snapPoint(composer_.draft());
            f.pickPending = true;
            pickAsked_ = true;
            viewportPickFor_.clear(); // one pick at a time: the newest mark's
            host.pickViewport(pt.x, pt.y);
        } else {
            f.pickWhy = "The viewport cannot be asked which node is there.";
        }
        return;
    }
    if (client == nullptr) {
        f.pickWhy = "The scene cannot be asked which node is there.";
        return;
    }
    const ResultView& target = f.target;
    if (!target.time) {
        f.pickWhy = "This result does not say which moment it shows, so the note is not snapped.";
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
    f.pickPending = true;
    f.probe = client->call(session::tool::render_probe,
                           nlohmann::json{{"time", *target.time}, {"aspect", aspect}, {"limit", 200}});
}

void NotesController::viewportPicked(const std::string& node, bool hit) {
    pickAsked_ = false;
    if (field_ && field_->pickPending && field_->surface == Surface::Viewport && !field_->probe.valid()) {
        field_->pickPending = false;
        if (hit && !node.empty()) {
            composer_.draft().node = node;
            field_->pickWhy.clear();
        } else {
            field_->pickWhy = "Nothing is under that point.";
        }
        return;
    }
    if (!viewportPickFor_.empty() && model != nullptr) {
        const std::string id = std::exchange(viewportPickFor_, std::string{});
        if (const auto snap = lateSnap(model->notes().find(id), hit ? node : std::string{})) {
            model->record(model->notes().snap(id, *snap));
            log::info("notes: #{} snapped to '{}'", model->notes().numberOf(id), *snap);
        } else {
            log::info("notes: #{} is not snapped (nothing is under that point)", model->notes().numberOf(id));
        }
    }
}

bool NotesController::drawField(Surface surface, const ViewRect& bounds, ScreenPoint at) {
    if (!field_ || model == nullptr || field_->surface != surface || field_->script) {
        return false;
    }
    Field& f = *field_;
    const bool opened = f.focus; // the frame it opened: the click that opened it is not a click away
    const ImGuiStyle& style = ImGui::GetStyle();
    const float h = ImGui::GetFrameHeight() + ImGui::GetTextLineHeight() + style.ItemSpacing.y + style.WindowPadding.y * 2.0f;
    const ScreenPoint pos = composerAnchor(bounds, at, kFieldWidth, h);
    ImGui::SetNextWindowPos(ImVec2(pos.x, pos.y), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(kFieldWidth, 0.0f), ImGuiCond_Always);
    if (f.focus) {
        ImGui::SetNextWindowFocus();
    }
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking |
                                   ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar |
                                   ImGuiWindowFlags_AlwaysAutoResize;
    bool onField = false;
    bool enter = false;
    bool deactivated = false;
    ImGui::PushStyleColor(ImGuiCol_Border, palette().accent);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.5f);
    // A card, not a bare field: the kit's inset and a group gap between the words and the status line (polish pass).
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(kit::metrics().inset, kit::metrics().gapGroup + 2.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 6.0f));
    if (ImGui::Begin("##notes.field", nullptr, flags)) {
        onField = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
        if (f.focus) {
            ImGui::SetKeyboardFocusHere();
            f.focus = false;
        }
        ImGui::SetNextItemWidth(-1.0f);
        enter = ImGui::InputTextWithHint("##words", composer_.editing() ? "The note's words" : "What should change here?",
                                         f.text.data(), f.text.size(), ImGuiInputTextFlags_EnterReturnsTrue);
        deactivated = ImGui::IsItemDeactivated();
        std::string status;
        if (composer_.editing()) {
            status = "Enter saves \xc2\xb7 Esc cancels";
        } else {
            const NoteDraft& d = composer_.draft();
            status = f.pickPending     ? std::string("Finding the node under it...")
                     : !d.node.empty() ? fmt::format("On {}", d.node)
                     : f.pickWhy.empty() ? std::string("No node")
                                         : f.pickWhy;
            status += "  \xc2\xb7  Enter adds \xc2\xb7 Esc cancels";
        }
        // The status line in the caption size, wrapped inside the card (AlwaysAutoResize would otherwise widen the
        // card to a long "why no node" reason).
        ImGui::PushTextWrapPos(kFieldWidth - kit::metrics().inset);
        kit::caption(status);
        ImGui::PopTextWrapPos();
        if (!f.pickWhy.empty() && ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", f.pickWhy.c_str());
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(4);
    ImGui::PopStyleColor();
    if (enter) {
        finishField(ComposeEnd::Enter);
    } else if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && (deactivated || onField)) {
        finishField(ComposeEnd::Escape);
    } else if (!opened && !onField &&
               (ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Right))) {
        finishField(ComposeEnd::Blur); // a click elsewhere keeps the words (and a new mark begins with its own field)
    }
    return onField;
}

void NotesController::drawListField() {
    if (!field_ || field_->surface != Surface::List || field_->script) {
        return;
    }
    Field& f = *field_;
    const bool opened = f.focus;
    NoteDraft& d = composer_.draft();
    ImGui::PushID("notes.time-field");
    ImGui::BeginGroup();
    if (f.focus) {
        ImGui::SetKeyboardFocusHere();
        f.focus = false;
    }
    ImGui::SetNextItemWidth(std::max(160.0f, ImGui::GetContentRegionAvail().x - 260.0f));
    const bool enter = ImGui::InputTextWithHint("##words", "A note on this moment", f.text.data(), f.text.size(),
                                                ImGuiInputTextFlags_EnterReturnsTrue);
    bool active = ImGui::IsItemActive();
    bool deactivated = ImGui::IsItemDeactivated();
    ImGui::SameLine();
    double from = d.time.value_or(0.0);
    ImGui::SetNextItemWidth(80.0f);
    if (ImGui::InputDouble("from", &from, 0.0, 0.0, "%.2f")) {
        d.time = std::max(0.0, from);
    }
    active = active || ImGui::IsItemActive();
    deactivated = deactivated || ImGui::IsItemDeactivated();
    ImGui::SameLine();
    ImGui::SetNextItemWidth(80.0f);
    ImGui::InputDouble("to (s)", &f.timeTo, 0.0, 0.0, "%.2f");
    active = active || ImGui::IsItemActive();
    deactivated = deactivated || ImGui::IsItemDeactivated();
    muted("Enter adds \xc2\xb7 Esc cancels \xc2\xb7 to 0: a moment, not a range");
    ImGui::EndGroup();
    const bool onField = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    ImGui::PopID();
    if (enter) {
        finishField(ComposeEnd::Enter);
    } else if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && (active || deactivated || onField)) {
        finishField(ComposeEnd::Escape);
    } else if (!opened && !onField && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        finishField(ComposeEnd::Blur);
    }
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
    if (ImGui::Button("Note  N")) {
        viewportTool_.active = !on;
    }
    if (on) {
        ImGui::PopStyleColor(2);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("The Note tool (N): click the picture to pin a note, drag to box one, then type and press "
                          "Enter. A note snaps to the node under it.");
    }
    if (on) {
        ImGui::SameLine();
        muted("Click to pin, drag for a box, then type");
    }
}

bool NotesController::drawViewport(const CanvasRect& image) {
    if (model == nullptr || !image.valid()) {
        return false;
    }
    viewportImage_ = viewRectOf(image);
    const ImGuiIO& io = ImGui::GetIO();
    if (image.hovered && ImGui::IsKeyPressed(ImGuiKey_N, false) && !io.KeyCtrl && !io.KeySuper && !io.KeyAlt &&
        viewportKey(NoteKey::N, io.WantTextInput) == KeyAction::ToggleTool) {
        viewportTool_.active = !viewportTool_.active;
    }
    const double t = now();
    NotesOverlayOptions o;
    o.time = t;
    o.window = 1.0;
    o.selectedId = selected_;
    o.nodeExists = host.nodeExists;
    o.interactive = !viewportTool_.dragging();
    const bool scene = host.sceneMode && host.sceneMode() && host.sceneAt;
    const bool hidden = host.hideMarks && host.hideMarks();
    std::vector<const Note*> mine;
    // Scene notes are drawn where their world point is on the picture now: a copy of the note placed there.
    sceneMarks_.clear();
    sceneMarks_.reserve(model->notes().all().size());
    for (const Note* n : shown()) {
        if (!onViewport(*n)) {
            continue;
        }
        if (!n->world) {
            mine.push_back(n);
            continue;
        }
        if (!scene || !host.sceneProject) {
            continue; // a scene note shows in Inspect only
        }
        if (const auto at = host.sceneProject(*n->world)) {
            Note m = *n;
            m.kind = "pin";
            m.x = (*at)[0];
            m.y = (*at)[1];
            m.time.reset();
            m.timeEnd.reset();
            sceneMarks_.push_back(std::move(m));
        }
    }
    for (const Note& m : sceneMarks_) {
        mine.push_back(&m);
    }
    if (hidden) {
        mine.clear();
    }
    marksDrawn_ = static_cast<int>(mine.size());
    const NotesOverlayResult r = drawNotesOverlay(ImGui::GetWindowDrawList(), image, mine, model->notes(), o);
    if (field_ && field_->surface == Surface::Viewport && !field_->script && !composer_.editing()) {
        drawDraftMark(ImGui::GetWindowDrawList(), image, composer_.draft());
    }
    if (!r.clicked.empty() && !viewportTool_.dragging()) {
        selected_ = r.clicked;
        if (const Note* n = model->notes().find(r.clicked); n != nullptr && n->world && host.frameScene) {
            host.frameScene(*n->world, n->node); // a click on a scene note's pin brings its place into view
        }
        if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            if (const Note* n = model->notes().find(r.clicked)) {
                beginEdit(*n, Surface::Viewport);
            }
        }
    }
    // ADR-2871: the clean view hides the marks already made, never the tool: a note can be taken with it on.
    const bool tooling = !ImGui::IsAnyItemHovered() && image.hovered && r.hovered.empty();
    if (auto draft = viewportTool_.update(image, tooling, scene ? "scene" : "viewport", t)) {
        if (scene) {
            // Inspect: the note marks a place in the scene, not a spot on this picture. A box marks its centre.
            const double u = draft->kind == "region" ? (draft->x + draft->x2) * 0.5 : draft->x;
            const double v = draft->kind == "region" ? (draft->y + draft->y2) * 0.5 : draft->y;
            if (const auto hit = host.sceneAt(u, v)) {
                draft->kind = "pin";
                draft->x = u;
                draft->y = v;
                draft->world = hit->world;
                draft->node = hit->node;
                draft->time.reset(); // a place stays; it is not a moment of the film
            } else {
                draft->source = "viewport";
            }
        }
        beginField(std::move(*draft), Surface::Viewport);
    }
    bool onField = false;
    if (field_ && field_->surface == Surface::Viewport) {
        onField = drawField(Surface::Viewport, viewportImage_, markCorner(viewportImage_, composer_.draft()));
    }
    return onField || !r.hovered.empty() || viewportTool_.dragging();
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
        // In place (ADR-2650): Enter or a click away saves, Esc cancels.
        if (editFocus_) {
            ImGui::SetKeyboardFocusHere();
            editFocus_ = false;
        }
        ImGui::SetNextItemWidth(width - (textX - top.x) - 8.0f);
        const bool enter = ImGui::InputText("##edit", editText_.data(), editText_.size(),
                                            ImGuiInputTextFlags_EnterReturnsTrue);
        const bool escape = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
        if (enter || ImGui::IsItemDeactivated()) {
            const ComposeEnd how = enter ? ComposeEnd::Enter : escape ? ComposeEnd::Escape : ComposeEnd::Blur;
            if (const auto text = editOutcome(n.text, editText_.data(), how)) {
                model->record(model->notes().setText(n.id, *text));
            }
            editing_.clear();
        }
    } else {
        ImGui::PushStyleColor(ImGuiCol_Text, dim ? p.textMuted : p.text);
        ImGui::TextUnformatted(n.text.empty() ? "(no words)" : n.text.c_str());
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            editing_ = n.id;
            editFocus_ = true;
            copyText(editText_, n.text);
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Double-click to edit the words");
        }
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
    if (n.kind == "time" && n.time) {
        // A time note made on a clip goes to that clip, on its frame; one made on the timeline moves the transport.
        if (ImGui::SmallButton("Go to time")) {
            if (n.outputFrame && !n.outputJob.empty() && host.seekClip) {
                host.seekClip(n.outputJob, static_cast<std::uint64_t>(std::max<std::int64_t>(0, *n.outputFrame)));
            } else if (host.seekTo) {
                host.seekTo(*n.time);
            }
            selected_ = n.id;
        }
        ImGui::SameLine();
    } else if (n.outputFrame) {
        if (ImGui::Button("Go to frame") && host.seekClip) {
            host.seekClip(n.outputJob, static_cast<std::uint64_t>(std::max<std::int64_t>(0, *n.outputFrame)));
            selected_ = n.id;
        }
        ImGui::SameLine();
    } else if (n.time) {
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
        editFocus_ = true;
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
        if (n.world && host.frameScene) { // a scene note: the click brings its place into view
            host.frameScene(*n.world, n.node);
        }
        if (n.outputFrame && host.seekClip) { // a clip note: the click puts the playhead on its frame (ADR-2730)
            host.seekClip(n.outputJob, static_cast<std::uint64_t>(std::max<std::int64_t>(0, *n.outputFrame)));
        }
    }
    ImGui::PopID();
    (void)lineH;
}
    // With a clip shown, the note is on that clip, at the frame under its playhead.
    if (clipNow_ && clipNow_->stamp + 2 >= ImGui::GetFrameCount()) {
        const ResultView& c = clipNow_->view;
        d.source = "result";
        d.outputJob = c.job;
        d.outputFile = c.file;
        d.outputSha = c.sha;
        d.outputCurrent = c.current;
        d.outputFrame = c.frame;
        d.outputClipTime = c.clipTime;
        if (c.time) {
            d.time = c.time;
        }
    }

void NotesController::beginTimeNote() {
    NoteDraft d;
    d.kind = "time";
    d.source = "viewport";
    d.time = now();
    beginField(std::move(d), Surface::List);
}

void NotesController::drawSection(float maxHeight) {
    if (model == nullptr || model->store == nullptr || !model->store->session.projectOpen()) {
        return;
    }
    const Palette& p = palette();
    const NotesModel& notes = model->notes();
    const std::size_t openCount = notes.openCount();
    std::size_t resolved = 0;
    for (const Note* n : notes.live()) {
        resolved += n->status == "resolved" ? 1 : 0;
    }
    const bool listField = field_ && field_->surface == Surface::List && !field_->script;
    // ADR-2671: no notes, no section. The picture teaches how to make the first one; Time note is in the panel's menu.
    if (notes.live().empty() && !listField && model->addressed().empty()) {
        return;
    }
    kit::gap(kit::Gap::Group);
    // The header: what there is, then the actions on the right, Request revision the primary one while notes are open.
    kit::row();
    kit::strong("Notes");
    ImGui::SameLine();
    muted(openCount == 0 ? std::string("none open") : fmt::format("{} open", openCount));
    const ImGuiStyle& style = ImGui::GetStyle();
    const auto buttonW = [&](const char* label) { return ImGui::CalcTextSize(label).x + style.FramePadding.x * 2.0f; };
    const float revisionW = std::max(kit::metrics().dialogButtonMinWidth,
                                     ImGui::CalcTextSize("Request revision").x + kit::metrics().dialogButtonPadX * 2.0f);
    const float resolvedW = ImGui::GetFrameHeight() + style.ItemInnerSpacing.x + ImGui::CalcTextSize("Resolved").x;
    float total = buttonW("Time note");
    total += resolved > 0 ? resolvedW + style.ItemSpacing.x : 0.0f;
    total += openCount > 0 ? revisionW + style.ItemSpacing.x : 0.0f;
    // Right-aligned on the header's line when they fit; a narrow region wraps them (ADR-2672).
    kit::sameLineRight(total);
    bool firstAction = true;
    if (resolved > 0) {
        ImGui::Checkbox("Resolved", &showResolved_);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Show the resolved notes too");
        }
        firstAction = false;
    }
    if (!firstAction) {
        kit::flow(buttonW("Time note"));
    }
    if (ImGui::Button("Time note")) {
        beginTimeNote();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("A note on a moment of the timeline, at the playhead: type, then Enter.");
    }
    if (openCount > 0) {
        kit::flow(revisionW);
        const session::Gate gate = host.revisionGate ? host.revisionGate() : session::Gate::ok();
        if (kit::dialogButton("Request revision", true, gate) && host.requestRevision) {
            host.requestRevision();
        }
        if (gate.enabled() && ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Start the next iteration with the open notes in its briefing. What you typed in the "
                              "message box goes with it.");
        }
    }
    // What the last iteration addressed.
    for (const CreateModel::Addressed& a : model->addressed()) {
        ImGui::PushID(a.iteration.c_str());
        kit::row();
        ImGui::PushStyleColor(ImGuiCol_Text, p.success);
        ImGui::TextUnformatted(fmt::format("Iteration #{} was sent {} note{}.", a.n, a.notes.size(),
                                           a.notes.size() == 1 ? "" : "s")
                                   .c_str());
        ImGui::PopStyleColor();
        ImGui::SameLine();
        if (ImGui::Button(a.notes.size() == 1 ? "Resolve it" : "Resolve them")) {
            model->record(model->notes().resolveSentWith(a.iteration));
        }
        ImGui::SameLine();
        if (ImGui::Button("Keep open")) {
            model->record(model->notes().reopenSentWith(a.iteration));
        }
        ImGui::PopID();
    }
    drawListField();
    const std::vector<const Note*> rows = shown();
    if (rows.empty()) {
        if (!notes.live().empty()) {
            muted("Every note is resolved. Tick Resolved to see them.", true);
        }
        return;
    }
    const float width = ImGui::GetContentRegionAvail().x;
    const float height = std::min(maxHeight, 8.0f + 66.0f * static_cast<float>(rows.size()));
    if (ImGui::BeginChild("notes-list", ImVec2(0.0f, height), ImGuiChildFlags_None)) {
        for (const Note* n : rows) {
            drawRow(*n, width - 4.0f);
        }
    }
    ImGui::EndChild();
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

// ---- the result viewer ------------------------------------------------------------------------------------------------

void NotesController::requestPin(const std::string& job, float x, float y) {
    pendingPin_ = PendingPin{job, ImVec2(x, y)};
}

void NotesController::drawViewerPane(ImDrawList& dl, const ViewerPane& pane) {
    if (model == nullptr || pane.card == nullptr || !pane.ready) {
        return;
    }
    const ResultCard& card = *pane.card;
    paneRects_[card.job] = PaneRect{pane.image, pane.pane, ImGui::GetFrameCount()};
    const CanvasRect rect{pane.image.x, pane.image.y, pane.image.w, pane.image.h, false};
    const ImVec2 m = ImGui::GetIO().MousePos;
    // ADR-2670: the stage's own hover, never `IsWindowHovered()`: on the press frame the stage button is the active item
    // and the window reads as not hovered, so a click on the picture was never seen.
    const bool overPicture = pane.hovered && pointerOnPicture(pane.pane, pane.image, m.x, m.y);
        if (pane.clip && pane.role == 'A') {
            clipNow_ = ClipNow{target, ImGui::GetFrameCount()}; // what a time note made now would be on
        }
    // The notes first, so a press on one selects it rather than starting a mark.
    // A clip's notes show while the playhead is on the frame they were made on (ADR-2730).
    std::vector<const Note*> mine;
    for (const Note* n : shown()) {
        if (onResult(*n, card.job) &&
            (!pane.clip || !n->outputFrame || static_cast<std::uint64_t>(*n->outputFrame) == pane.clipFrame)) {
            mine.push_back(n);
        }
    }
    NotesOverlayOptions o;
    o.window = 1e12;
    o.selectedId = selected_;
    o.nodeExists = host.nodeExists;
    o.interactive = !paneTool_.dragging() && pane.hovered;
    o.visibleX = pane.pane.x;
    o.visibleY = pane.pane.y;
    o.visibleW = pane.pane.w;
    o.visibleH = pane.pane.h;
    const NotesOverlayResult r = drawNotesOverlay(&dl, rect, mine, model->notes(), o);
    if (!r.clicked.empty() && !paneTool_.dragging()) {
        selected_ = r.clicked;
        if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            if (const Note* n = model->notes().find(r.clicked)) {
                beginEdit(*n, Surface::Pane);
            }
        }
    }
    // The mark of the note being written stays on the picture while its field is open (it is the saved note's own look, so
    // saving hands it over with no gap).
    if (field_ && field_->surface == Surface::Pane && !field_->script && !composer_.editing() &&
        composer_.draft().outputJob == card.job &&
        (!pane.clip || (composer_.draft().outputFrame &&
                        static_cast<std::uint64_t>(*composer_.draft().outputFrame) == pane.clipFrame))) {
        drawDraftMark(&dl, rect, composer_.draft(), pane.pane);
    }
    // ADR-2671: how to note is taught on the picture, not in a paragraph above it: while the pointer is on a result with
    // no notes (or always, until the project has its first note), a quiet hint at the picture's foot.
    // Once: on the pane under the pointer, or on A while nothing is hovered (a wipe or side by side has two panes).
    const bool pointerHere = pane.hovered && pane.pane.contains(m.x, m.y);
    if (mine.empty() && !field_ && !paneTool_.dragging() &&
        (pointerHere || (!pane.hovered && pane.role == 'A' && model->notes().live().empty()))) {
        const char* hint = "Space + click to pin a note  \xc2\xb7  Space + drag to box one";
        const ImVec2 sz = ImGui::CalcTextSize(hint);
        const float padX = 8.0f;
        const float padY = 4.0f;
        const float w = sz.x + padX * 2.0f;
        const float h = sz.y + padY * 2.0f;
        if (w + 16.0f < pane.pane.w && h * 3.0f < pane.pane.h) {
            const float x = pane.pane.x + (pane.pane.w - w) * 0.5f;
            const float y = pane.pane.y + pane.pane.h - h * 2.0f - 14.0f; // above the facts caption
            ImVec4 ground = ImGui::ColorConvertU32ToFloat4(palette().ground);
            ground.w *= 0.78f;
            dl.AddRectFilled(ImVec2(x, y), ImVec2(x + w, y + h), ImGui::ColorConvertFloat4ToU32(ground), h * 0.5f);
            dl.AddText(ImVec2(x + padX, y + padY), palette().textMuted, hint);
        }
    }
    // The gesture: a click pins, a drag boxes. It belongs to the pane it started on, so the other pane leaves it alone.
    paneTool_.active = true;
    if (paneOwner_ == 0 || paneOwner_ == pane.role) {
        const bool over = pane.marking && overPicture && r.hovered.empty();
        ResultView target = viewFor(card);
        if (pane.clip) {
            // A clip: the frame under the playhead, and the project moment it shows (the clip's start plus its time).
            target.file = card.video;
            target.sha.clear();
            target.frame = static_cast<std::int64_t>(pane.clipFrame);
            target.clipTime = pane.clipFps > 0.0 ? static_cast<double>(pane.clipFrame) / pane.clipFps : 0.0;
            if (target.time) {
                *target.time += *target.clipTime;
            }
        }
        if (pane.sourceWidth > 0 && pane.sourceHeight > 0) {
            target.aspect = static_cast<double>(pane.sourceWidth) / static_cast<double>(pane.sourceHeight);
        }
        std::optional<NoteDraft> made = paneTool_.update(rect, over, "result", target.time);
        if (!made && pendingPin_ && pendingPin_->job == card.job) {
            // The viewer's menu asked for a pin here: the same mark a Space + click makes.
            const auto u = [&](float x) { return std::clamp(static_cast<double>((x - rect.x) / rect.width), 0.0, 1.0); };
            const auto v = [&](float y) { return std::clamp(static_cast<double>((y - rect.y) / rect.height), 0.0, 1.0); };
            const double minSpan = 6.0 / std::max(1.0f, std::min(rect.width, rect.height));
            made = draftFromGesture(u(pendingPin_->at.x), v(pendingPin_->at.y), u(pendingPin_->at.x), v(pendingPin_->at.y),
                                    minSpan, "result", target.time);
        }
        if (pendingPin_ && pendingPin_->job == card.job) {
            pendingPin_.reset();
        }
        if (auto draft = std::move(made)) {
            // The release may be off the picture's visible part; the draft is clamped to the picture.
            draft->outputJob = target.job;
            draft->outputFile = target.file;
            draft->outputSha = target.sha;
            draft->outputCurrent = target.current;
            draft->outputFrame = target.frame;
            draft->outputClipTime = target.clipTime;
            beginField(std::move(*draft), Surface::Pane, &target);
        }
        paneOwner_ = paneTool_.dragging() ? pane.role : char(0);
    }
}

void NotesController::drawViewerField(const ResultViewer& viewer) {
    if (model == nullptr) {
        return;
    }
    const bool viewerHovered = viewer.hovered();
    const ImGuiIO& io = ImGui::GetIO();
    if (viewerHovered && !field_) {
        const bool hasSelection = !selected_.empty() && model->notes().find(selected_) != nullptr;
        const auto key = [&](ImGuiKey k, NoteKey nk) {
            return ImGui::IsKeyPressed(k, false) ? viewerKey(nk, io.WantTextInput, hasSelection) : KeyAction::None;
        };
        for (const KeyAction a : {key(ImGuiKey_Delete, NoteKey::Delete), key(ImGuiKey_Backspace, NoteKey::Backspace),
                                  key(ImGuiKey_Escape, NoteKey::Escape)}) {
            if (a == KeyAction::RemoveSelected) {
                model->record(model->notes().remove(selected_));
                selected_.clear();
            } else if (a == KeyAction::ClearSelection) {
                selected_.clear();
            }
        }
    }
    if (!field_ || field_->surface != Surface::Pane) {
        return;
    }
    const std::string& job = composer_.draft().outputJob;
    const auto it = paneRects_.find(job);
    if (it == paneRects_.end() || it->second.frame != ImGui::GetFrameCount()) {
        const bool shown = std::any_of(viewer.panes().begin(), viewer.panes().end(), [&](const ViewerPane& p) {
            return p.card != nullptr && p.card->job == job;
        });
        if (!shown) {
            finishField(ComposeEnd::Blur); // its result is no longer in the viewer: keep what was typed
        }
        return; // shown but its picture is not drawn yet: the field waits for it
    }
    (void)drawField(Surface::Pane, it->second.visible, markCorner(it->second.image, composer_.draft()));
}

// ---- scripts --------------------------------------------------------------------------------------------------------------

void NotesController::scriptGesture(double x0, double y0, double x1, double y1, const std::string& text) {
    if (model == nullptr) {
        return;
    }
    NoteDraft d = draftFromGesture(x0, y0, x1, y1, 0.01, "viewport", std::optional<double>(now()));
    beginField(std::move(d), Surface::Viewport);
    field_->script = true;
    copyText(field_->text, text);
    finishField(ComposeEnd::Enter);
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
    beginField(std::move(d), Surface::Pane, &target);
    field_->script = true;
    copyText(field_->text, text);
    finishField(ComposeEnd::Enter);
}

void NotesController::scriptOpenField(const ResultCard& card, double x, double y, const std::string& text) {
    if (model == nullptr) {
        return;
    }
    const ResultView target = viewFor(card);
    NoteDraft d = draftFromGesture(x, y, x, y, 0.01, "result", target.time);
    d.outputJob = target.job;
    d.outputFile = target.file;
    d.outputSha = target.sha;
    d.outputCurrent = target.current;
    beginField(std::move(d), Surface::Pane, &target);
    copyText(field_->text, text);
}

std::string NotesController::scriptTimeNote(double seconds, const std::string& text) {
    NoteDraft d;
    d.kind = "time";
    d.time = seconds >= 0.0 ? seconds : now();
    d.text = text;
    return model != nullptr ? model->addNote(d, std::chrono::system_clock::now()) : std::string{};
}

} // namespace avgen::ui::workspace
