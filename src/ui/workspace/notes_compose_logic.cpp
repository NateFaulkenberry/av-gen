#include "ui/workspace/notes_compose_logic.hpp"

#include <algorithm>
#include <cmath>

namespace avgen::ui::workspace {

namespace {

std::string trimmed(const std::string& s) {
    const auto a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) {
        return {};
    }
    const auto b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

} // namespace

ComposeOutcome InlineComposer::begin(NoteDraft draft) {
    ComposeOutcome before = finish(ComposeEnd::Blur);
    open_ = true;
    draft_ = std::move(draft);
    editId_.clear();
    original_.clear();
    text_.clear();
    return before;
}

ComposeOutcome InlineComposer::beginEdit(const Note& note) {
    ComposeOutcome before = finish(ComposeEnd::Blur);
    open_ = true;
    draft_ = NoteDraft{};
    draft_.kind = note.kind;
    draft_.source = note.source;
    draft_.x = note.x;
    draft_.y = note.y;
    draft_.x2 = note.x2;
    draft_.y2 = note.y2;
    draft_.time = note.time;
    draft_.timeEnd = note.timeEnd;
    draft_.node = note.node;
    draft_.outputJob = note.outputJob;
    draft_.outputFile = note.outputFile;
    editId_ = note.id;
    original_ = note.text;
    text_ = note.text;
    return before;
}

ComposeOutcome InlineComposer::finish(ComposeEnd how) {
    ComposeOutcome out;
    if (!open_) {
        return out;
    }
    open_ = false;
    const std::string words = trimmed(text_);
    if (!editId_.empty()) {
        if (const auto text = editOutcome(original_, text_, how)) {
            out.kind = ComposeOutcome::Kind::Edit;
            out.editId = editId_;
            out.text = *text;
        } else {
            out.kind = ComposeOutcome::Kind::Drop;
        }
    } else if (how == ComposeEnd::Escape || words.empty()) {
        out.kind = ComposeOutcome::Kind::Drop;
    } else {
        out.kind = ComposeOutcome::Kind::Add;
        out.draft = draft_;
        out.draft.text = words;
    }
    editId_.clear();
    original_.clear();
    text_.clear();
    return out;
}

std::optional<std::string> lateSnap(const Note* current, const std::string& node) {
    if (current == nullptr || node.empty() || current->status == "deleted" || !current->node.empty() ||
        current->kind == "time") {
        return std::nullopt;
    }
    return node;
}

std::optional<std::string> editOutcome(const std::string& original, const std::string& edited, ComposeEnd how) {
    if (how == ComposeEnd::Escape) {
        return std::nullopt;
    }
    std::string words = trimmed(edited);
    if (words.empty() || words == original) {
        return std::nullopt;
    }
    return words;
}

ScreenPoint markCorner(const ViewRect& image, const NoteDraft& d) {
    if (d.kind == "region") {
        const auto [x, y] = fromImagePoint(image, static_cast<float>(std::max(d.x, d.x2)),
                                           static_cast<float>(std::max(d.y, d.y2)));
        return {x, y};
    }
    if (d.kind == "pin") {
        const auto [x, y] = fromImagePoint(image, static_cast<float>(d.x), static_cast<float>(d.y));
        return {x, y};
    }
    return {image.x, image.y};
}

ScreenPoint markCorner(const ViewRect& image, const Note& note) {
    NoteDraft d;
    d.kind = note.kind;
    d.x = note.x;
    d.y = note.y;
    d.x2 = note.x2;
    d.y2 = note.y2;
    return markCorner(image, d);
}

ScreenPoint composerAnchor(const ViewRect& bounds, ScreenPoint at, float w, float h, float gap) {
    float x = at.x + gap;
    float y = at.y + gap;
    if (x + w > bounds.x + bounds.w) {
        x = at.x - gap - w; // flip to the left of the mark
    }
    if (y + h > bounds.y + bounds.h) {
        y = at.y - gap - h; // and above it
    }
    // Then keep it inside (a pane narrower than the field pins it to the left edge).
    x = std::max(bounds.x, std::min(x, bounds.x + bounds.w - w));
    y = std::max(bounds.y, std::min(y, bounds.y + bounds.h - h));
    return {x, y};
}

ViewerPress viewerPress(PointerButton button, bool wipe, float px, float dividerX, bool onNote, bool space, float grab) {
    if (button == PointerButton::Right) {
        return ViewerPress::Menu;
    }
    if (button != PointerButton::Left) {
        return ViewerPress::None;
    }
    if (wipe && std::abs(px - dividerX) <= grab) {
        return ViewerPress::Divider;
    }
    if (onNote) {
        return ViewerPress::None;
    }
    return space ? ViewerPress::Mark : ViewerPress::Pan;
}

KeyAction viewerKey(NoteKey key, bool typing, bool hasSelection) {
    if (typing) {
        return KeyAction::None;
    }
    switch (key) {
    case NoteKey::F: return KeyAction::Fit;
    case NoteKey::One: return KeyAction::OneToOne;
    case NoteKey::Delete:
    case NoteKey::Backspace: return hasSelection ? KeyAction::RemoveSelected : KeyAction::None;
    case NoteKey::Escape: return hasSelection ? KeyAction::ClearSelection : KeyAction::None;
    case NoteKey::N: return KeyAction::None;
    }
    return KeyAction::None;
}

KeyAction viewportKey(NoteKey key, bool typing) {
    return !typing && key == NoteKey::N ? KeyAction::ToggleTool : KeyAction::None;
}

} // namespace avgen::ui::workspace
