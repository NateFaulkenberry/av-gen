#include "ui/workspace/notes_panel.hpp"

#include "core/log.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/image_cache.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/workspace/notes_viewer_logic.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <functional>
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
    enteredAt_ = -1;
    composer_ = InlineComposer{};
    field_.reset();
    parked_.clear();
    gestureJob_.clear();
    lateSnaps_.clear();
    viewportPickFor_.clear();
    selected_.clear();
    editing_.clear();
    pickAsked_ = false;
    viewportTool_.active = false;
    paneOwner_ = 0;
    paneRects_.clear();
    stroke_.reset();
    shownFrame_.clear();
}

bool NotesController::holds(const std::string& job) const {
    if (job.empty()) {
        return false;
    }
    const bool writing = field_ && field_->surface == Surface::Pane && !field_->script && composer_.draft().outputJob == job;
    return writing || (stroke_ && stroke_->target.job == job) || (paneTool_.dragging() && gestureJob_ == job);
}

namespace {
bool hasWords(const char* text) { return std::string_view(text).find_first_not_of(" \t\r\n") != std::string_view::npos; }
} // namespace

void NotesController::keep(InlineComposer& composer, Field& field) {
    composer.setText(field.text.data());
    if (composer.draft().kind == "time" && field.timeTo > composer.draft().time.value_or(0.0)) {
        composer.draft().timeEnd = field.timeTo;
    }
    // Words typed over a note that has been sent since are a note of their own: the sent one keeps what was sent.
    if (composer.editing() && model != nullptr) {
        const Note* edited = model->notes().find(composer.editId());
        if (edited != nullptr && edited->status == "sent" && edited->text != field.text.data() && hasWords(field.text.data())) {
            NoteDraft draft = composer.draft();
            draft.text = field.text.data();
            (void)model->addNote(draft, std::chrono::system_clock::now());
            return;
        }
    }
    apply(composer.finish(ComposeEnd::Enter), field);
}

void NotesController::keepDrafts() {
    if (model == nullptr) {
        return;
    }
    for (auto& [job, parked] : parked_) {
        keep(parked.composer, parked.field);
    }
    parked_.clear();
    if (field_ && !field_->script) {
        keep(composer_, *field_);
        composer_ = InlineComposer{};
        field_.reset();
    }
    // Words being changed in the list's own row.
    if (!editing_.empty()) {
        if (const Note* n = model->notes().find(editing_)) {
            if (const auto text = editOutcome(n->text, editText_.data(), ComposeEnd::Blur)) {
                model->record(model->notes().setText(editing_, *text));
            }
        }
        editing_.clear();
    }
}

std::size_t NotesController::draftsWithWords() const {
    std::size_t out = 0;
    for (const auto& [job, parked] : parked_) {
        out += !parked.composer.editing() && hasWords(parked.field.text.data()) ? 1 : 0;
    }
    out += field_ && !field_->script && !composer_.editing() && hasWords(field_->text.data()) ? 1 : 0;
    return out;
}

void NotesController::park() {
    composer_.setText(field_->text.data());
    const std::string job = composer_.draft().outputJob;
    // One picture holds one note being written: an older one still put away becomes a note now.
    if (const auto it = parked_.find(job); it != parked_.end()) {
        keep(it->second.composer, it->second.field);
    }
    parked_.insert_or_assign(job, Parked{std::move(composer_), std::move(*field_)});
    composer_ = InlineComposer{};
    field_.reset();
}

void NotesController::unpark(const ResultViewer& viewer) {
    for (const ViewerPane& pane : viewer.panes()) {
        const auto it = pane.card == nullptr ? parked_.end() : parked_.find(pane.card->job);
        if (it == parked_.end()) {
            continue;
        }
        // Words being edited on a note that has since been removed or sent have nothing to go back to.
        const Note* edited = it->second.composer.editing() ? model->notes().find(it->second.composer.editId()) : nullptr;
        if (it->second.composer.editing() && (edited == nullptr || edited->status != "open")) {
            parked_.erase(it);
            continue;
        }
        composer_ = std::move(it->second.composer);
        field_ = std::move(it->second.field);
        field_->focus = false;
        parked_.erase(it);
        return;
    }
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
    static std::uint64_t fieldSerial = 0;
    next.pickKey = fmt::format("notes.pick.{}", ++fieldSerial);
    next.surface = surface;
    if (target != nullptr) {
        next.target = *target;
    }
    if (field_ && field_->surface == Surface::Pane && surface != Surface::Pane && !field_->script) {
        park();
    }
    closeForNewField();
    (void)composer_.begin(std::move(draft));
    field_ = std::move(next);
    startPick();
}

void NotesController::beginEdit(const Note& note, Surface surface) {
    if (field_ && field_->surface == Surface::Pane && surface != Surface::Pane && !field_->script) {
        park();
    }
    Note edited = note; // closing the open field may add a note, which moves the model's notes
    closeForNewField();
    if (model != nullptr) {
        if (const Note* current = model->notes().find(edited.id)) {
            edited = *current; // with the words just kept, when the open field was this note's
        }
    }
    (void)composer_.beginEdit(edited);
    field_ = Field{};
    field_->surface = surface;
    copyText(field_->text, edited.text);
    composer_.setText(edited.text);
    selected_ = edited.id;
}

// The open field's words are kept as a click elsewhere keeps them. A script's words are in the composer already.
void NotesController::closeForNewField() {
    if (field_ && !field_->script) {
        finishField(ComposeEnd::Blur);
    } else if (field_) {
        const ComposeOutcome out = composer_.finish(ComposeEnd::Blur);
        apply(out, *field_);
        field_.reset();
    }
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
    if (how == ComposeEnd::Enter && !done.script && out.kind != ComposeOutcome::Kind::Drop) {
        enteredAt_ = ImGui::GetFrameCount();
    }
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
    // ADR-3356: finding the node builds a private copy of the project and replays it to that moment: seconds on a large
    // project. The field is drawn at once; the node arrives when it is found (the call is the looks runner's, not the
    // frame's), and a newer pick from this field replaces an older one. While a show runs the look is not made.
    if (model != nullptr && model->store != nullptr && model->store->show.active) {
        f.pickWhy = "The note is not snapped to a node while a show is running.";
        return;
    }
    f.pickPending = true;
    session::CallSpec spec;
    spec.supersedeKey = f.pickKey;
    f.probe = client->call(session::tool::render_probe,
                           nlohmann::json{{"time", *target.time}, {"aspect", aspect}, {"limit", 200}}, std::move(spec));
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
    ImGui::PushStyleColor(ImGuiCol_Border, palette().warning);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.5f);
    // A card, not a bare field: the kit's inset and a group gap between the words and the status line (polish pass).
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(kit::metrics().inset, kit::metrics().gapGroup + 2.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, kit::metrics().radiusPopup);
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
        if (opened || ImGui::IsItemActive()) {
            typingAt_ = ImGui::GetFrameCount();
        }
        std::string status;
        if (composer_.editing()) {
            status = "Editing the note";
        } else {
            const NoteDraft& d = composer_.draft();
            status = f.pickPending     ? std::string("Finding the node under it...")
                     : !d.node.empty() ? fmt::format("On {}", d.node)
                     : f.pickWhy.empty() ? std::string("No node")
                                         : f.pickWhy;
        }
        // The status line in the caption size, wrapped inside the card (AlwaysAutoResize would otherwise widen the
        // card to a long "why no node" reason).
        ImGui::PushTextWrapPos(kFieldWidth - kit::metrics().inset);
        kit::caption(status);
        ImGui::PopTextWrapPos();
        if (!f.pickWhy.empty() && ImGui::IsItemHovered()) {
            ui::tooltip("%s", f.pickWhy.c_str());
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(4);
    ImGui::PopStyleColor();
    if (enter) {
        finishField(ComposeEnd::Enter);
    } else if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && (deactivated || onField)) {
        finishField(ComposeEnd::Escape);
    } else if (surface != Surface::Pane && !opened && !onField &&
               (ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Right))) {
        finishField(ComposeEnd::Blur); // a click elsewhere keeps the words (and a new mark begins with its own field)
    }
    return onField;
}

bool NotesController::typing() const {
    // Create updates before it draws, so the last frame is the newest answer.
    return stroke_ || ((field_ || !editing_.empty()) && typingAt_ >= ImGui::GetFrameCount() - 1);
}

void NotesController::drawListField() {
    if (!field_ || field_->surface != Surface::List || field_->script) {
        return;
    }
    typingAt_ = ImGui::GetFrameCount();
    Field& f = *field_;
    const bool opened = f.focus;
    NoteDraft& d = composer_.draft();
    ImGui::PushID("notes.time-field");
    ImGui::BeginGroup();
    if (f.focus) {
        ImGui::SetKeyboardFocusHere();
        f.focus = false;
    }
    const float full = ImGui::GetContentRegionAvail().x;
    const float number = 64.0f;
    const float gap = kit::metrics().gapGroup;
    const float words = ImGui::CalcTextSize("From").x + ImGui::CalcTextSize("To").x;
    const float add = kit::buttonSize("Add", {.kind = kit::ButtonKind::Primary}).x;
    ImGui::SetNextItemWidth(std::max(120.0f, full - words - number * 2.0f - add - gap * 6.0f));
    bool enter = ImGui::InputTextWithHint("##words", "A note on this moment", f.text.data(), f.text.size(),
                                          ImGuiInputTextFlags_EnterReturnsTrue);
    bool active = ImGui::IsItemActive();
    bool deactivated = ImGui::IsItemDeactivated();
    const auto seconds = [&](const char* label, const char* id, double& value, const char* tip) {
        ImGui::SameLine(0.0f, gap);
        ImGui::AlignTextToFramePadding();
        muted(label);
        ImGui::SameLine(0.0f, gap);
        ImGui::SetNextItemWidth(number);
        const kit::MonoScope mono;
        const bool changed = kit::typed(id, &value, "%.2f");
        active = active || ImGui::IsItemActive();
        deactivated = deactivated || ImGui::IsItemDeactivated();
        if (ImGui::IsItemHovered()) {
            ui::tooltip("%s", tip);
        }
        return changed;
    };
    double from = d.time.value_or(0.0);
    if (seconds("From", "##from", from, "Seconds")) {
        d.time = std::max(0.0, from);
    }
    (void)seconds("To", "##to", f.timeTo, "Seconds; 0 is a moment, not a range");
    ImGui::SameLine(0.0f, gap);
    enter = kit::button("Add", {.kind = kit::ButtonKind::Primary}) || enter;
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

bool NotesController::drawViewport(const CanvasRect& image) {
    if (model == nullptr || !image.valid()) {
        return false;
    }
    viewportImage_ = viewRectOf(image);
    const ImGuiIO& io = ImGui::GetIO();
    // A note is made with Cmd held over the picture, nobody typing; a gesture that began with Cmd stays the notes' to its
    // end, even if Cmd is let go first.
    viewportTool_.active =
        viewportTool_.dragging() || (image.hovered && noteModifierHeld(io) && !io.WantTextInput);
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
        finishViewportDraft(*draft, scene);
        beginField(std::move(*draft), Surface::Viewport);
    }
    bool onField = false;
    if (field_ && field_->surface == Surface::Viewport) {
        onField = drawField(Surface::Viewport, viewportImage_, markCorner(viewportImage_, composer_.draft()));
    }
    return onField || !r.hovered.empty() || viewportTool_.dragging();
}

void NotesController::finishViewportDraft(NoteDraft& draft, bool scene) {
    if (!scene) {
        return;
    }
    // Inspect: the note marks a place in the scene, not a spot on this picture. A box marks its centre.
    const double u = draft.kind == "region" ? (draft.x + draft.x2) * 0.5 : draft.x;
    const double v = draft.kind == "region" ? (draft.y + draft.y2) * 0.5 : draft.y;
    if (const auto hit = host.sceneAt(u, v)) {
        draft.kind = "pin";
        draft.x = u;
        draft.y = v;
        draft.world = hit->world;
        draft.node = hit->node;
        draft.time.reset(); // a place stays; it is not a moment of the film
    } else {
        draft.source = "viewport";
    }
}

void NotesController::pinViewportAt(const CanvasRect& image, float x, float y) {
    if (model == nullptr || !image.valid()) {
        return;
    }
    const double u = static_cast<double>((x - image.x) / image.width);
    const double v = static_cast<double>((y - image.y) / image.height);
    const bool scene = host.sceneMode && host.sceneMode() && host.sceneAt;
    NoteDraft draft = draftFromGesture(u, v, u, v, 1.0, scene ? "scene" : "viewport", now());
    viewportImage_ = viewRectOf(image);
    finishViewportDraft(draft, scene);
    beginField(std::move(draft), Surface::Viewport);
}

// ---- the list ----------------------------------------------------------------------------------------------------------

std::vector<const Note*> NotesController::shown() const {
    std::vector<const Note*> out;
    if (model == nullptr) {
        return out;
    }
    for (const Note* n : model->notes().live()) {
        // What is still to be sent: a note sent with a message (or resolved before) has nothing left to do in the list. It
        // stays stored, and the thread shows it with its request.
        if (n->status == "open") {
            out.push_back(n);
        }
    }
    return out;
}

namespace {

ImU32 penColour();
ImU32 outlineColour();

// A part that scrolls, on the ground of the region it is in.
bool quietChild(const char* id, float height) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, 0);
    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, 0);
    const bool open = ImGui::BeginChild(id, ImVec2(0.0f, height), ImGuiChildFlags_None);
    ImGui::PopStyleColor(2);
    return open;
}

constexpr float kNoteRow = 30.0f;
constexpr float kNoteLead = 27.0f; // from the row's left edge to its words

} // namespace

// One note: its number, its words (all of them, on as many lines as they need), what it is on, and its buttons.
void NotesController::drawRow(const Note& n, float width) {
    const Palette& p = palette();
    const bool drawing = isDrawing(n);
    const bool editing = !drawing && editing_ == n.id;
    const NodeLink link = drawing ? NodeLink::None : nodeLink(n, host.nodeExists);
    const ImVec2 top = ImGui::GetCursorScreenPos();
    const float right = top.x + width;
    const float midY = top.y + kNoteRow * 0.5f;
    const float lineH = ImGui::GetTextLineHeight();
    ImGui::PushID(n.id.c_str());

    // The buttons, at the end of the first line.
    struct Act {
        const char* label;
        const char* icon;
        std::string tooltip;
        session::Gate gate;
        bool on;
        std::function<void()> run;
    };
    std::vector<Act> acts;
    const auto off = [](std::string why) { return session::Gate{session::GateState::Disabled, std::move(why), {}}; };
    if (drawing) {
        if (n.outputFrame) {
            acts.push_back({"Go to frame", kit::icon::kPlay, "Go to frame", session::Gate::ok(), false, [&] { goTo(n); }});
        }
        acts.push_back({"Delete", kit::icon::kTrash, "Delete", session::Gate::ok(), false, [&] { eraseDrawing(n.id); }});
    } else {
        // A time note made on a clip goes to that clip, on its frame; one made on the timeline moves the transport.
        if (n.outputFrame || n.time) {
            const char* label = n.kind != "time" && n.outputFrame ? "Go to frame" : "Go to time";
            acts.push_back({label, kit::icon::kPlay, label, session::Gate::ok(), false, [&] { goTo(n); }});
        }
        acts.push_back({"Open in Inspect", kit::icon::kInspect, link == NodeLink::Snapped ? "Open " + n.node + " in Inspect" : std::string("Open in Inspect"),
                        link == NodeLink::Removed                           ? off("The object is no longer in the scene")
                        : link == NodeLink::Snapped && host.openInInspect ? session::Gate::ok()
                                                                          : off("This note is not on an object"),
                        false, [&] {
                            host.openInInspect(n.node);
                            selected_ = n.id;
                        }});
        if (link == NodeLink::None) {
            const std::string sel = host.selectedNode ? host.selectedNode() : std::string{};
            acts.push_back({"Snap to selected", kit::icon::kSnap, "Put it on " + sel, sel.empty() ? off("Select an object in Inspect first") : session::Gate::ok(), false,
                            [this, id = n.id, sel] { model->record(model->notes().snap(id, sel)); }});
        } else {
            acts.push_back({"Unsnap", kit::icon::kSnap, "Take it off " + n.node, session::Gate::ok(), true, [this, id = n.id] { model->record(model->notes().unsnap(id)); }});
        }
        acts.push_back({"Edit", kit::icon::kEdit, "Edit", session::Gate::ok(), editing, [&] {
                            editing_ = n.id;
                            editFocus_ = true;
                            copyText(editText_, n.text);
                        }});
        acts.push_back({"Delete", kit::icon::kTrash, "Delete", session::Gate::ok(), false, [this, id = n.id] { model->record(model->notes().remove(id)); }});
    }
    const float side = 26.0f;
    const float high = kit::buttonSize("Delete", {.icon = kit::icon::kTrash, .wordless = true, .width = side}).y;
    const float actsX = right - static_cast<float>(acts.size()) * (side + 4.0f) + 4.0f;

    // What it is on: the moment, the picture or the place, the object.
    std::string where = whereLabel(n);
    if (const std::string m = momentLabel(n); !m.empty()) {
        where = m + ", " + where;
    }
    const std::string object = link == NodeLink::Snapped ? n.node : link == NodeLink::Removed ? std::string("object removed") : std::string{};
    const auto textW = [](std::string_view t) { return ImGui::CalcTextSize(t.data(), t.data() + t.size()).x; };
    const bool under = width < 420.0f; // no room beside the words: on a line of its own
    const float metaRoom = under ? width - kNoteLead : (actsX - 12.0f - top.x - kNoteLead) * 0.45f;
    const float objectW = object.empty() ? 0.0f : std::min(textW(object), metaRoom * 0.5f) + 9.0f;
    const std::string shownWhere = kit::ellipsize(where, std::max(1.0f, metaRoom - objectW), textW);
    const std::string shownObject = object.empty() ? object : kit::ellipsize(object, std::max(1.0f, objectW - 9.0f), textW);
    const float metaW = textW(shownWhere) + (object.empty() ? 0.0f : 9.0f + textW(shownObject));
    const float wordsW = std::max(40.0f, (under ? actsX : actsX - 12.0f - metaW - 4.0f) - 12.0f - top.x - kNoteLead);

    float bottom = top.y + kNoteRow;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->ChannelsSplit(2); // the chosen row's ground goes under it, once its height is known
    dl->ChannelsSetCurrent(1);
    if (editing) {
        typingAt_ = ImGui::GetFrameCount();
        // In place: Enter or a click away saves, Escape cancels.
        ImGui::SetCursorScreenPos(ImVec2(top.x + kNoteLead - 6.0f, midY - ImGui::GetFrameHeight() * 0.5f));
        if (editFocus_) {
            ImGui::SetKeyboardFocusHere();
            editFocus_ = false;
        }
        ImGui::SetNextItemWidth(actsX - 12.0f - top.x - kNoteLead + 6.0f);
        const bool enter = ImGui::InputText("##edit", editText_.data(), editText_.size(), ImGuiInputTextFlags_EnterReturnsTrue);
        const bool escape = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
        if (enter || ImGui::IsItemDeactivated()) {
            const ComposeEnd how = enter ? ComposeEnd::Enter : escape ? ComposeEnd::Escape : ComposeEnd::Blur;
            if (const auto text = editOutcome(n.text, editText_.data(), how)) {
                model->record(model->notes().setText(n.id, *text));
            }
            editing_.clear();
            if (enter) {
                enteredAt_ = ImGui::GetFrameCount();
            }
        }
    } else {
        ImGui::SetCursorScreenPos(ImVec2(top.x + kNoteLead, midY - lineH * 0.5f));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wordsW);
        ImGui::TextUnformatted(drawing ? "Drawing" : n.text.empty() ? "(no words)" : n.text.c_str());
        ImGui::PopTextWrapPos();
        bottom = std::max(bottom, ImGui::GetItemRectMax().y + (kNoteRow - lineH) * 0.5f);
        if (!drawing && ImGui::IsItemHovered()) {
            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                editing_ = n.id;
                editFocus_ = true;
                copyText(editText_, n.text);
            }
            ui::tooltip("Double-click to edit the words");
        }
    }
    if (!editing) {
        const float metaX = under ? top.x + kNoteLead : actsX - 12.0f - metaW;
        const float metaY = under ? bottom - (kNoteRow - lineH) * 0.5f + lineH * 0.5f + 3.0f : midY;
        kit::textAt(dl, metaX, metaY, shownWhere, p.textMuted);
        if (!object.empty()) {
            kit::textAt(dl, metaX + textW(shownWhere) + 9.0f, metaY, shownObject, link == NodeLink::Removed ? p.warning : p.accent);
        }
        bottom = under ? metaY + lineH * 0.5f + 7.0f : bottom;
        if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(ImVec2(metaX, metaY - lineH), ImVec2(metaX + metaW, metaY + lineH))) {
            std::string tip = fmt::format("{} on {}", drawing ? "A drawing" : n.kind == "region" ? "An area" : n.kind == "pin" ? "A point" : "A moment", where);
            for (const Iteration& it : model->log().iterations()) {
                if (!n.iteration.empty() && it.id == n.iteration) {
                    tip += fmt::format(", made on iteration {}", it.n);
                }
            }
            if (link == NodeLink::Snapped) {
                tip += "\nOn " + n.node;
            } else if (link == NodeLink::Removed) {
                tip += fmt::format("\n\"{}\" is no longer in the scene. The note keeps its place and its words.", n.node);
            }
            ui::tooltip("%s", tip.c_str());
        }
    }
    std::function<void()> pressed;
    float x = actsX;
    for (const Act& a : acts) {
        ImGui::SetCursorScreenPos(ImVec2(x, midY - high * 0.5f));
        if (kit::button(a.label, {.kind = kit::ButtonKind::Quiet, .icon = a.icon, .tooltip = a.tooltip.c_str(), .wordless = true, .on = a.on, .ink = a.on ? p.accent : 0, .width = side}, a.gate)) {
            pressed = a.run;
        }
        x += side + 4.0f;
    }
    const ImVec2 c(top.x + 9.0f, midY);
    if (drawing) {
        dl->AddCircleFilled(c, 9.0f, outlineColour());
        dl->AddCircleFilled(c, 7.0f, penColour());
    } else {
        dl->AddCircleFilled(c, 9.0f, n.author == "person" ? p.warning : p.agent);
        const kit::StrongScope strong;
        const std::string number = std::to_string(model->notes().numberOf(n.id));
        kit::textAt(dl, c.x - textW(number) * 0.5f, c.y, number, p.ground);
    }
    dl->ChannelsSetCurrent(0);
    const ImVec2 end(right, bottom);
    if (n.id == selected_) {
        dl->AddRectFilled(ImVec2(top.x - 4.0f, top.y + 1.0f), ImVec2(end.x, end.y), p.selected, kit::metrics().radiusCard);
    }
    dl->AddLine(top, ImVec2(right, top.y), p.line);
    dl->ChannelsMerge();
    // A click on the row, not on one of its buttons, chooses it and shows what it is on.
    if (!pressed && ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(top, end) && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGui::IsAnyItemHovered()) {
        selected_ = n.id;
        if (n.world && host.frameScene) {
            host.frameScene(*n.world, n.node);
        }
        if (n.outputFrame && host.seekClip) {
            host.seekClip(n);
        }
    }
    ImGui::SetCursorScreenPos(top);
    ImGui::Dummy(ImVec2(width, std::max(1.0f, bottom - top.y - ImGui::GetStyle().ItemSpacing.y)));
    ImGui::PopID();
    if (pressed) { // last: it may take the note away
        pressed();
    }
}

void NotesController::goTo(const Note& n) {
    selected_ = n.id;
    if (n.outputFrame && host.seekClip && (n.kind != "time" || !n.outputJob.empty())) {
        host.seekClip(n);
    } else if (n.time && host.seekTo) {
        host.seekTo(*n.time);
    }
}

void NotesController::beginTimeNote() {
    NoteDraft d;
    d.kind = "time";
    d.source = "viewport";
    d.time = now();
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
    beginField(std::move(d), Surface::List);
}

float NotesController::listHeight(float cap) const {
    if (model == nullptr || model->store == nullptr || !model->store->session.projectOpen()) {
        return 0.0f;
    }
    const bool listField = field_ && field_->surface == Surface::List && !field_->script;
    const std::size_t rows = shown().size();
    if (rows == 0 && !listField) {
        return 0.0f;
    }
    const float fieldH = listField ? ImGui::GetFrameHeight() + 10.0f : 0.0f;
    const float list = rows == 0 ? 0.0f : rows == listRows_ ? listH_ : 30.0f * static_cast<float>(rows); // as last drawn
    return std::min(cap, kListHead + fieldH + list);
}

void NotesController::drawList(float height) {
    if (height <= 0.0f || model == nullptr) {
        return;
    }
    // The open notes sit above the message box: the list grows with each note up to `height`, then scrolls. A note leaves it
    // when it is sent with a message (it stays stored with that request).
    const Palette& p = palette();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    const std::vector<const Note*> rows = shown();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddLine(ImVec2(ImGui::GetWindowPos().x, at.y), ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowWidth(), at.y), p.line); // from one side of the column to the other
    const float midY = at.y + kListHead * 0.5f;
    float x = at.x;
    {
        const kit::StrongScope strong;
        kit::textAt(dl, x, midY, "Notes", p.text);
        x += ImGui::CalcTextSize("Notes").x + 9.0f;
    }
    if (!rows.empty()) {
        kit::textAt(dl, x, midY, fmt::format("{} go{} with your next message", rows.size(), rows.size() == 1 ? "es" : ""), p.textMuted);
    }
    ImGui::Dummy(ImVec2(width, std::max(1.0f, kListHead - ImGui::GetStyle().ItemSpacing.y)));
    drawListField();
    const float rest = at.y + height - ImGui::GetCursorScreenPos().y;
    if (rest > 1.0f && quietChild("notes-list", rest)) {
        const float top = ImGui::GetCursorPosY();
        for (const Note* n : rows) {
            drawRow(*n, ImGui::GetContentRegionAvail().x);
        }
        listRows_ = rows.size();
        listH_ = ImGui::GetCursorPosY() - top;
    }
    if (rest > 1.0f) {
        ImGui::EndChild();
    }
}

// ---- results ---------------------------------------------------------------------------------------------------------

void NotesController::drawMarks(ImDrawList* list, const CanvasRect& picture, const ResultCard& card) {
    if (model == nullptr || list == nullptr) {
        return;
    }
    std::vector<const Note*> mine;
    for (const Note* n : shown()) {
        if (noteOnCard(*n, card) && !isDrawing(*n)) {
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

NotesController::ResultView NotesController::paneTarget(const ViewerPane& pane) const {
    const ResultCard& card = *pane.card;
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
    return target;
}

void NotesController::drawViewerPane(ImDrawList& dl, const ViewerPane& pane) {
    if (model == nullptr || pane.card == nullptr || !pane.ready) {
        return;
    }
    const ResultCard& card = *pane.card;
    paneRects_[card.job] = PaneRect{pane.image, pane.pane, ImGui::GetFrameCount()};
    shownFrame_[card.job] = pane.clip ? std::optional<std::int64_t>(static_cast<std::int64_t>(pane.clipFrame)) : std::nullopt;
    const CanvasRect rect{pane.image.x, pane.image.y, pane.image.w, pane.image.h, false};
    const ImVec2 m = ImGui::GetIO().MousePos;
    // ADR-2670: the stage's own hover, never `IsWindowHovered()`: on the press frame the stage button is the active item
    // and the window reads as not hovered, so a click on the picture was never seen.
    const bool overPicture = pane.hovered && pointerOnPicture(pane.pane, pane.image, m.x, m.y);
    // The notes first, so a press on one selects it rather than starting a mark.
    // A clip's notes show while the playhead is on the frame they were made on (ADR-2730).
    std::vector<const Note*> mine;
    for (const Note* n : shown()) {
        if (noteOnCard(*n, card) && !isDrawing(*n) &&
            (!pane.clip || !n->outputFrame || static_cast<std::uint64_t>(*n->outputFrame) == pane.clipFrame)) {
            mine.push_back(n);
        }
    }
    NotesOverlayOptions o;
    o.window = 1e12;
    o.selectedId = selected_;
    o.nodeExists = host.nodeExists;
    o.interactive = !paneTool_.dragging() && pane.hovered && !pane.drawing && !stroke_;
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
    // ADR-3271: the drawings on this picture (at this frame), and the stroke being made.
    drawDrawings(dl, pane);
    if (!stroke_ && pane.drawing && overPicture && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        LiveStroke live;
        live.owner = pane.role;
        live.target = paneTarget(pane);
        live.arrow = pane.drawArrow;
        live.points.push_back(DrawPt{std::clamp((m.x - pane.image.x) / std::max(1.0f, pane.image.w), 0.0f, 1.0f),
                                     std::clamp((m.y - pane.image.y) / std::max(1.0f, pane.image.h), 0.0f, 1.0f)});
        stroke_ = std::move(live);
    } else if (stroke_ && stroke_->owner == pane.role && stroke_->target.job == card.job &&
               ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        const DrawPt next{std::clamp((m.x - pane.image.x) / std::max(1.0f, pane.image.w), 0.0f, 1.0f),
                          std::clamp((m.y - pane.image.y) / std::max(1.0f, pane.image.h), 0.0f, 1.0f)};
        const DrawPt last = stroke_->points.back();
        const float dx = (next.x - last.x) * pane.image.w;
        const float dy = (next.y - last.y) * pane.image.h;
        if (dx * dx + dy * dy >= 0.5f * 0.5f) {
            stroke_->points.push_back(next);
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
        const char* hint = "Cmd + click to pin a note  \xc2\xb7  Cmd + drag to box one";
        const ImVec2 sz = ImGui::CalcTextSize(hint);
        const float padX = 8.0f;
        const float padY = 4.0f;
        const float w = sz.x + padX * 2.0f;
        const float h = sz.y + padY * 2.0f;
        if (w + 16.0f < pane.pane.w && h * 3.0f < pane.pane.h) {
            const float x = pane.pane.x + (pane.pane.w - w) * 0.5f;
            const float y = pane.pane.y + pane.pane.h - h * 2.0f - 14.0f; // above the facts caption
            const OverPicture dark; // it can lie on the picture, like the names above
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
        ResultView target = paneTarget(pane);
        if (pane.clip && pane.role == 'A') {
            clipNow_ = ClipNow{target, ImGui::GetFrameCount()}; // what a time note made now would be on
        }
        std::optional<NoteDraft> made = paneTool_.update(rect, over, "result", target.time);
        if (!made && pendingPin_ && pendingPin_->job == card.job) {
            // The viewer's menu asked for a pin here: the same mark a Cmd + click makes.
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
        gestureJob_ = paneTool_.dragging() ? card.job : std::string();
    }
}

void NotesController::drawViewerField(const ResultViewer& viewer) {
    if (model == nullptr) {
        return;
    }
    const bool viewerHovered = viewer.hovered();
    const ImGuiIO& io = ImGui::GetIO();
    // ADR-3271: a stroke ends when the left button comes up, wherever the pointer is; a stroke whose picture is gone ends
    // with nothing kept.
    if (stroke_ && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        const auto it = paneRects_.find(stroke_->target.job);
        if (it != paneRects_.end()) {
            finishStroke(it->second.image);
        }
        stroke_.reset();
    }
    if (field_ && field_->surface == Surface::Pane && !field_->script && viewerHovered && !io.WantTextInput &&
        ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        finishField(ComposeEnd::Escape);
    } else if (viewerHovered && !io.WantTextInput) {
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
    if (!field_) {
        unpark(viewer);
    }
    if (!field_ || field_->surface != Surface::Pane) {
        return;
    }
    const std::string job = composer_.draft().outputJob;
    const auto it = paneRects_.find(job);
    if (it == paneRects_.end() || it->second.frame != ImGui::GetFrameCount()) {
        const bool shown = std::any_of(viewer.panes().begin(), viewer.panes().end(), [&](const ViewerPane& p) {
            return p.card != nullptr && p.card->job == job;
        });
        if (!shown) {
            if (field_->script) {
                finishField(ComposeEnd::Blur);
            } else {
                park(); // its result is not the one shown: kept until it is
                unpark(viewer);
            }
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

// ---- the pencil (ADR-3271) ----------------------------------------------------------------------------------------------

namespace avgen::ui::workspace {

namespace {

constexpr float kMinStrokePx = 4.0f;

ImU32 penColour() { return palette().pen; }
ImU32 outlineColour() { return palette().penOutline; }

StrokeData strokeOf(const Note& n) {
    StrokeData d;
    d.shape = n.shape;
    d.points = n.points;
    return d;
}

// Draws strokes the way the marked copy paints them: every outline, then every colour.
void paintOnScreen(ImDrawList& dl, const std::vector<StrokeData>& strokes, const ViewRect& image) {
    std::vector<std::vector<std::vector<DrawPt>>> lines;
    for (const StrokeData& s : strokes) {
        lines.push_back(strokePolylines(s, DrawPt{image.x, image.y}, DrawPt{image.w, image.h}, kArrowHeadScreen));
    }
    for (int pass = 0; pass < 2; ++pass) {
        const float width = pass == 0 ? kPenScreenWidth + kPenScreenOutline * 2.0f : kPenScreenWidth;
        const ImU32 colour = pass == 0 ? outlineColour() : penColour();
        for (const auto& stroke : lines) {
            for (const auto& poly : stroke) {
                std::vector<ImVec2> pts;
                pts.reserve(poly.size());
                for (const DrawPt& p : poly) {
                    pts.emplace_back(p.x, p.y);
                }
                if (pts.size() >= 2) {
                    dl.AddPolyline(pts.data(), static_cast<int>(pts.size()), colour, ImDrawFlags_RoundCornersAll, width);
                }
                if (!pts.empty()) {
                    dl.AddCircleFilled(pts.front(), width * 0.5f, colour);
                    dl.AddCircleFilled(pts.back(), width * 0.5f, colour);
                }
            }
        }
    }
}

} // namespace

std::vector<std::string> NotesController::drawingsOn(const std::string& job) const {
    std::vector<std::string> ids;
    if (model == nullptr) {
        return ids;
    }
    std::optional<std::int64_t> frame;
    if (const auto it = shownFrame_.find(job); it != shownFrame_.end()) {
        frame = it->second;
    }
    for (const Note* n : model->notes().openDrawings()) {
        if (onResult(*n, job) && (!frame || !n->outputFrame || *n->outputFrame == *frame)) {
            ids.push_back(n->id);
        }
    }
    return ids;
}

bool NotesController::hasDrawings(const std::string& job) const { return !drawingsOn(job).empty(); }

void NotesController::drawDrawings(ImDrawList& dl, const ViewerPane& pane) {
    if (model == nullptr || pane.card == nullptr) {
        return;
    }
    std::vector<StrokeData> strokes;
    for (const Note* n : shown()) {
        if (isDrawing(*n) && noteOnCard(*n, *pane.card) &&
            (!pane.clip || !n->outputFrame || static_cast<std::uint64_t>(*n->outputFrame) == pane.clipFrame)) {
            strokes.push_back(strokeOf(*n));
        }
    }
    if (stroke_ && stroke_->owner == pane.role && stroke_->target.job == pane.card->job && !stroke_->points.empty()) {
        StrokeData live;
        live.shape = stroke_->arrow ? "arrow" : "line";
        live.points = flatten(stroke_->arrow ? std::vector<DrawPt>{stroke_->points.front(), stroke_->points.back()}
                                             : stroke_->points);
        strokes.push_back(std::move(live));
    }
    if (!strokes.empty()) {
        paintOnScreen(dl, strokes, pane.image);
    }
}

void NotesController::finishStroke(const ViewRect& image) {
    if (!stroke_ || model == nullptr) {
        return;
    }
    LiveStroke s = std::move(*stroke_);
    stroke_.reset();
    StrokeData data;
    data.shape = s.arrow ? "arrow" : "line";
    data.points = flatten(s.arrow ? std::vector<DrawPt>{s.points.front(), s.points.back()} : tidyStroke(s.points));
    if (!strokeWorthKeeping(data, kMinStrokePx / std::max(1.0f, std::min(image.w, image.h)))) {
        return; // a click, not a stroke
    }
    NoteDraft draft;
    draft.kind = "drawing";
    draft.shape = data.shape;
    draft.points = data.points;
    draft.source = "result";
    draft.x = data.points[0];
    draft.y = data.points[1];
    draft.time = s.target.time;
    draft.outputJob = s.target.job;
    draft.outputFile = s.target.file;
    draft.outputSha = s.target.sha;
    draft.outputCurrent = s.target.current;
    draft.outputFrame = s.target.frame;
    draft.outputClipTime = s.target.clipTime;
    const std::string id = model->addNote(draft, std::chrono::system_clock::now());
    if (id.empty() || !host.recordEdit) {
        return;
    }
    CreateModel* m = model;
    const std::uint64_t resets = m->resets();
    host.recordEdit(s.arrow ? "Draw Arrow" : "Draw", {id}, [m, resets, id](bool forward) {
        if (m->resets() != resets) {
            return;
        }
        const Note* n = m->notes().find(id);
        if (n == nullptr) {
            return;
        }
        if (forward && n->status == "deleted") {
            m->record(m->notes().reopen(id));
        } else if (!forward && n->status == "open") {
            m->record(m->notes().remove(id));
        }
    });
}

void NotesController::eraseDrawings(const std::string& job) {
    if (model == nullptr) {
        return;
    }
    const std::vector<std::string> ids = drawingsOn(job);
    if (ids.empty()) {
        return;
    }
    for (const std::string& id : ids) {
        model->record(model->notes().remove(id));
    }
    if (!host.recordEdit) {
        return;
    }
    CreateModel* m = model;
    const std::uint64_t resets = m->resets();
    host.recordEdit("Erase Drawings", ids, [m, resets, ids](bool forward) {
        if (m->resets() != resets) {
            return;
        }
        for (const std::string& id : ids) {
            const Note* n = m->notes().find(id);
            if (n == nullptr) {
                continue;
            }
            if (!forward && n->status == "deleted") {
                m->record(m->notes().reopen(id)); // taking back the erase brings the drawing back
            } else if (forward && n->status == "open") {
                m->record(m->notes().remove(id));
            }
        }
    });
}

// One drawing away, as one step of the app's undo.
void NotesController::eraseDrawing(const std::string& id) {
    model->record(model->notes().remove(id));
    if (host.recordEdit) {
        CreateModel* m = model;
        const std::uint64_t resets = m->resets();
        host.recordEdit("Erase Drawing", {id}, [m, resets, id](bool forward) {
            if (m->resets() != resets) {
                return;
            }
            const Note* note = m->notes().find(id);
            if (note == nullptr) {
                return;
            }
            if (!forward && note->status == "deleted") {
                m->record(m->notes().reopen(id));
            } else if (forward && note->status == "open") {
                m->record(m->notes().remove(id));
            }
        });
    }
}

} // namespace avgen::ui::workspace
