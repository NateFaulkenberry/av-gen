// What is under the strip (ADR-3453): the cards of the thing that is chosen, then the piece's scenes and performers.
#include "ui/sequence_panel.hpp"

#include "analysis/analysis_track.hpp"
#include "analysis/span_profile.hpp"
#include "app/engine.hpp"
#include "app/song_director.hpp"
#include "scene/composition.hpp"
#include "seq/layer_sink.hpp"
#include "seq/section_performance.hpp"
#include "song/section_cue.hpp"
#include "ui/kit/controls.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/menu.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/shortcuts.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/treatment_editor_logic.hpp"
#include "ui/ui_logic.hpp"

#include <fmt/format.h>
#include <glm/trigonometric.hpp> // degrees/radians for the drift control
#include <imgui.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace avgen::ui {
namespace {

constexpr float kWide = 1200.0f;   // three cards beside one another from here
constexpr float kMiddle = 760.0f;  // two
constexpr float kTime = 96.0f;     // a field that says a time
constexpr float kFar = 100000.0f;

std::string clock(double seconds) {
    seconds = std::max(seconds, 0.0);
    const int minutes = static_cast<int>(seconds / 60.0);
    return fmt::format("{}:{:05.2f}", minutes, seconds - minutes * 60.0);
}

// The cards beside one another, as many as there is room for. `f(i)` draws the i-th.
template <class F> void cards(const char* id, int count, F&& f) {
    const float room = ImGui::GetContentRegionAvail().x;
    const int columns = std::min(count, room >= kWide ? 3 : room >= kMiddle ? 2 : 1);
    if (columns < 2) {
        for (int i = 0; i < count; ++i) {
            f(i);
        }
        return;
    }
    const std::array<float, 3> shares{1.0f, 1.0f, 1.0f};
    if (kit::beginColumns(id, std::span(shares).first(static_cast<std::size_t>(columns)))) {
        for (int i = 0; i < count; ++i) {
            if (i > 0 && i < columns) {
                kit::nextColumn();
            }
            f(i); // what does not fit beside the others goes under the last
        }
        kit::endColumns();
    }
}

// A number in a row of its own.
bool numberRow(const char* label, float* value, float speed, float low, float high, const char* format, const char* tip = nullptr,
               float width = kTime + 14.0f) {
    (void)kit::fieldRow(label);
    const bool changed = kit::number((std::string("##") + label).c_str(), value, low, high, format, width, speed);
    kit::rowTip(tip);
    return changed;
}
bool secondsRow(const char* label, double* value, float speed, float low, float high, const char* tip = nullptr) {
    auto v = static_cast<float>(*value);
    if (!numberRow(label, &v, speed, low, high, "%.2f s", tip)) {
        return false;
    }
    *value = static_cast<double>(v);
    return true;
}
bool placeRow(const char* label, float* xyz, float speed, int count = 3, const char* format = "%.2f", float low = -kFar, float high = kFar) {
    (void)kit::fieldRow(label);
    return kit::numbers((std::string("##") + label).c_str(), xyz, count, low, high, format, speed);
}
bool pickRow(const char* label, int* current, const char* const* names, int count, const char* tip = nullptr) {
    (void)kit::fieldRow(label);
    const bool changed = kit::combo((std::string("##") + label).c_str(), current, names, count);
    kit::rowTip(tip);
    return changed;
}
bool textField(const char* label, std::string& value) {
    char buffer[128];
    std::snprintf(buffer, sizeof(buffer), "%s", value.c_str());
    (void)kit::fieldRow(label);
    if (!ImGui::InputText((std::string("##") + label).c_str(), buffer, sizeof(buffer))) {
        return false;
    }
    value = buffer;
    return true;
}
// The piece's performers to choose from, "None" first; true when `id` changed.
bool performerRow(const char* label, const seq::Sequence& piece, std::string& id) {
    std::vector<const char*> names{"None"};
    int current = 0;
    for (std::size_t i = 0; i < piece.actors.size(); ++i) {
        names.push_back(piece.actors[i].id.c_str());
        if (piece.actors[i].id == id) {
            current = static_cast<int>(i) + 1;
        }
    }
    if (!pickRow(label, &current, names.data(), static_cast<int>(names.size()))) {
        return false;
    }
    id = current == 0 ? std::string{} : piece.actors[static_cast<std::size_t>(current - 1)].id;
    return true;
}
bool removeMark(const char* tip) {
    const float side = kit::metrics().fieldHeight;
    return kit::iconButton("##remove", kit::icon::kTrash, tip, session::Gate::ok(), palette().textMuted, ImVec2(side, side));
}
// The width left in a row that ends with a remove button.
float beforeMark() { return std::max(40.0f, ImGui::GetContentRegionAvail().x - kit::metrics().fieldHeight - kit::metrics().itemSpacingX); }

} // namespace

void SequencePanel::drawInspector(app::Engine& engine) {
    seq::Sequence& piece = engine.sequence();
    const auto shown = [this](std::size_t count) { return selected_ >= 0 && static_cast<std::size_t>(selected_) < count; };
    // The chosen thing first, then what belongs to the whole piece.
    bool any = false;
    bool locked = false;
    switch (selection_) {
    case Selection::Shot:
        if ((any = shown(piece.shots.size()))) {
            drawShotInspector(engine, piece.shots[static_cast<std::size_t>(selected_)]);
        }
        break;
    case Selection::Actor:
        if ((any = shown(piece.actors.size()))) {
            locked = actorLocked(engine, selected_); // ADR-3011: a track in a locked group is shown, not edited
            drawActorInspector(engine, piece.actors[static_cast<std::size_t>(selected_)], locked);
        }
        break;
    case Selection::Overlay:
        if ((any = shown(piece.overlays.size()))) {
            drawOverlayInspector(engine, piece.overlays[static_cast<std::size_t>(selected_)]);
        }
        break;
    case Selection::Section:
        if ((any = shown(piece.sectionTimeline.sections.size()))) {
            drawSectionInspector(engine, static_cast<std::size_t>(selected_));
        }
        break;
    case Selection::Clip: {
        // A clip is edited under Audio..., where clips are added and removed.
        const auto& clips = engine.audioClips();
        if (audioSelected_ >= 0 && audioSelected_ < static_cast<int>(clips.size())) {
            const audio::AudioClip& clip = clips[static_cast<std::size_t>(audioSelected_)];
            if (kit::beginCard({.id = "Audio clip", .title = "Audio clip", .state = {.text = clip.name.empty() ? clip.file.filename().string() : clip.name}})) {
                kit::textRow("File", clip.file.filename().string());
                kit::textRow("Starts at", clock(clip.startSeconds));
                kit::textRow("Volume", fmt::format("{:.2f}", clip.gain));
                if (kit::button("Audio clips...", {.tooltip = "Its volume, its place, its fades, and removing it"})) {
                    openAudioClips_ = true;
                }
            }
            kit::endCard();
        }
        break;
    }
    case Selection::None: break;
    }
    drawSceneSlots(engine);
    drawPerformerRules(engine);
    if (any) {
        drawDelete(engine, locked);
    }
}

// The button under it all that removes the chosen thing.
void SequencePanel::drawDelete(app::Engine& engine, bool locked) {
    seq::Sequence& piece = engine.sequence();
    const char* label = "Delete shot";
    const char* tip = nullptr;
    session::Gate gate = session::Gate::ok();
    switch (selection_) {
    case Selection::Actor: label = "Delete actor"; break;
    case Selection::Overlay:
        label = shownOverlayIsGraphic(piece) ? "Delete graphic" : "Delete lyric";
        break;
    case Selection::Section:
        label = "Delete section";
        tip = "Its time goes to the section before it, so the song stays covered.";
        if (piece.sectionTimeline.sections.size() <= 1) {
            gate = {session::GateState::Disabled, "The song needs one section", {}};
        }
        break;
    case Selection::Shot:
    case Selection::Clip:
    case Selection::None: break;
    }
    if (locked) {
        gate = {session::GateState::Disabled, "Its group is locked", {}};
    }
    if (!kit::button(label, {.icon = kit::icon::kTrash, .tooltip = tip}, gate)) {
        return;
    }
    const auto at = static_cast<std::ptrdiff_t>(selected_);
    switch (selection_) {
    case Selection::Shot: piece.shots.erase(piece.shots.begin() + at); break;
    case Selection::Actor: piece.actors.erase(piece.actors.begin() + at); break;
    case Selection::Overlay: piece.overlays.erase(piece.overlays.begin() + at); break;
    case Selection::Section:
        if (!song::removeSection(piece.sectionTimeline, static_cast<std::size_t>(selected_))) {
            return;
        }
        piece.refreshSectionMarkers();
        break;
    case Selection::Clip:
    case Selection::None: return;
    }
    selection_ = Selection::None;
    selected_ = -1;
    touch();
}

bool SequencePanel::shownOverlayIsGraphic(const seq::Sequence& piece) const {
    const auto i = static_cast<std::size_t>(std::max(selected_, 0));
    return i < piece.overlays.size() && piece.overlays[i].kind == seq::OverlayKind::Shape;
}

// ---- a section ----------------------------------------------------------------------------------------------------------

void SequencePanel::drawSectionInspector(app::Engine& engine, std::size_t index) {
    seq::Sequence& piece = engine.sequence();
    cards("##section", 2, [&](int which) {
        song::Section& section = piece.sectionTimeline.sections[index];
        if (which == 0) {
            if (kit::beginCard({.id = "Section", .title = "Section", .state = {.text = piece.shotLanguage.displayName(section)}})) {
                drawSectionFields(engine, index);
            }
            kit::endCard();
            return;
        }
        // ADR-899: what `section.energy` says while the playhead is here, and what the sound under it measures.
        if (kit::beginCard({.id = "Song", .title = "In the song", .state = {.text = fmt::format("{:.1f} s", section.durationSeconds())}})) {
            kit::textRow("From", fmt::format("{}  ({:.6f} s)", clock(section.startSeconds), section.startSeconds));
            kit::textRow("To", fmt::format("{}  ({:.6f} s)", clock(section.endSeconds), section.endSeconds));
            kit::textRow("Energy", fmt::format("{:.2f}", section.energy));
            kit::rowTip("What the signal section.energy says in this section. Route it to move anything with the section.");
            if (const analysis::AnalysisTrack* track = engine.track(); track != nullptr && !track->empty()) {
                const analysis::SpanProfile p = analysis::profileSpan(*track, section.startSeconds, section.endSeconds);
                if (p.measured()) {
                    kit::textRow("Measured", fmt::format("energy {:.2f}, {:.1f} onsets a second, brightness {:.0f} Hz", p.energy, p.onsetRate, p.brightnessHz));
                    kit::rowTip("The sound under this section, measured the same however loud it is.");
                }
            }
            // ADR-247: what a person changed is kept, field by field, when the song is analyzed again.
            const std::vector<std::string> fields = song::sectionFieldNames(section.edited);
            std::string origin = section.authored ? "Made by hand" : "Found in the song";
            if (!section.authored && !fields.empty()) {
                origin = "Changed by hand: ";
                for (std::size_t i = 0; i < fields.size(); ++i) {
                    origin += (i == 0 ? "" : ", ") + fields[i];
                }
            }
            const bool kept = section.authored || !fields.empty();
            kit::textRow("Comes from", origin, kept ? kit::Tone::Warning : kit::Tone::Plain);
            kit::rowTip(kept ? "Kept when you analyze the song again" : nullptr);
            // ADR-356: the same cut as Cmd+click and the menu make.
            if (kit::button("Split at playhead")) {
                if (performSlice(engine, planSliceAt(engine, StripLane::Sections, engine.timelineClock().seconds, -1))) {
                    status_ = "Split. The new section is yours and stays when you analyze again.";
                }
            }
        }
        kit::endCard();
    });
    if (index < piece.sectionTimeline.sections.size()) {
        drawTreatmentSettings(engine, index);
    }
}

void SequencePanel::drawSectionFields(app::Engine& engine, std::size_t index) {
    seq::Sequence& piece = engine.sequence();
    song::Section& section = piece.sectionTimeline.sections[index];
    std::strncpy(labelBuffer_, section.label.c_str(), sizeof(labelBuffer_) - 1);
    labelBuffer_[sizeof(labelBuffer_) - 1] = '\0';
    (void)kit::fieldRow("Name");
    if (ImGui::InputText("##name", labelBuffer_, sizeof(labelBuffer_)) && song::setSectionLabel(piece.sectionTimeline, index, labelBuffer_)) {
        piece.refreshSectionMarkers();
        touch();
    }
    kit::rowTip("What events call this section. Empty: the name of its type.");

    // The type, from the project's own words for its sections, the built-in ones and the added ones together.
    {
        const std::vector<const song::SectionType*> types = piece.shotLanguage.types();
        int current = 0;
        std::vector<const char*> names;
        names.reserve(types.size());
        for (std::size_t i = 0; i < types.size(); ++i) {
            names.push_back(types[i]->name.c_str());
            if (types[i]->id == section.type) {
                current = static_cast<int>(i);
            }
        }
        const float add = kit::buttonSize("New type...", {.icon = kit::icon::kAdd}).x;
        (void)kit::fieldRow("Type", -(add + kit::metrics().itemSpacingX));
        if (!names.empty() && kit::combo("##type", &current, names.data(), static_cast<int>(names.size())) &&
            song::setSectionType(piece.sectionTimeline, index, types[static_cast<std::size_t>(current)]->id, piece.shotLanguage)) {
            piece.refreshSectionMarkers();
            touch();
            sectionsEdited();
        }
        if (static_cast<std::size_t>(current) < types.size()) {
            kit::rowTip(types[static_cast<std::size_t>(current)]->description.c_str());
        }
        ImGui::SameLine();
        if (kit::button("New type...", {.icon = kit::icon::kAdd, .tooltip = "Add a section type of your own, with how its shots usually look"})) {
            newTypeName_[0] = '\0';
            newTypeDescription_[0] = '\0';
            newTypeIntent_ = 0;
            ImGui::OpenPopup("new-section-type");
        }
        drawNewType(engine, index);
    }

    // The treatment. The first entry takes the section's own choice away, so it follows its type again.
    const song::SectionType* type = piece.shotLanguage.type(section.type);
    const std::vector<const song::ShotIntent*> intents = piece.shotLanguage.intents();
    std::vector<std::string> owned;
    const song::ShotIntent* usual = type != nullptr ? piece.shotLanguage.intent(type->defaultShotIntent) : nullptr;
    owned.emplace_back(type != nullptr ? fmt::format("As its type ({})", usual != nullptr ? usual->name : type->defaultShotIntent) : std::string("As its type"));
    int current = 0;
    for (std::size_t i = 0; i < intents.size(); ++i) {
        owned.push_back(intents[i]->name);
        if (section.shotIntent && *section.shotIntent == intents[i]->id) {
            current = static_cast<int>(i) + 1;
        }
    }
    std::vector<const char*> names;
    names.reserve(owned.size());
    for (const std::string& n : owned) {
        names.push_back(n.c_str());
    }
    if (pickRow("Treatment", &current, names.data(), static_cast<int>(names.size()), "How this section is shot. As its type: another type changes it too.")) {
        const bool ok = current == 0 ? song::clearSectionShotIntent(piece.sectionTimeline, index)
                                     : song::setSectionShotIntent(piece.sectionTimeline, index, intents[static_cast<std::size_t>(current - 1)]->id, piece.shotLanguage);
        if (ok) {
            touch();
            sectionsEdited();
        }
    }
    // ADR-921: what the treatment does to the cutting, where it is chosen.
    const song::ShotIntent& treatment = piece.shotLanguage.intentFor(section);
    kit::textRow("Cuts", app::arcCutNote(treatment.arc));
    kit::rowTip("How often Song Mode cuts in this section. Shortest shot, Shortest build shot and Longest shot in the Direction rows of "
                "Camera set the range; the treatment and the music set where in it this section is. Every cut is on a beat.");
    if (treatment.arc != song::Arc::Steady) {
        const std::vector<song::SectionCue> cues = song::cueSheet(piece.sectionTimeline, piece.shotLanguage);
        if (index < cues.size()) {
            const song::SectionCue& cue = cues[index];
            kit::textRow("Cut rate", fmt::format("{:.0f}% at the start, {:.0f}% at the end", cue.intentAt(cue.startSeconds).cutFrequency * 100.0f,
                                                 cue.intentAt(cue.endSeconds).cutFrequency * 100.0f));
        }
    }
}

void SequencePanel::drawNewType(app::Engine& engine, std::size_t index) {
    seq::Sequence& piece = engine.sequence();
    const kit::MenuLook look;
    if (!ImGui::BeginPopup("new-section-type")) {
        return;
    }
    ImGui::Dummy(ImVec2(360.0f, 0.0f));
    kit::strong("New section type");
    (void)kit::fieldRow("Name");
    ImGui::InputText("##new-name", newTypeName_, sizeof(newTypeName_));
    (void)kit::fieldRow("What it is");
    ImGui::InputText("##new-description", newTypeDescription_, sizeof(newTypeDescription_));
    const std::vector<const song::ShotIntent*> intents = piece.shotLanguage.intents();
    std::vector<const char*> names;
    names.reserve(intents.size());
    for (const song::ShotIntent* intent : intents) {
        names.push_back(intent->name.c_str());
    }
    (void)pickRow("Treatment", &newTypeIntent_, names.data(), static_cast<int>(names.size()));
    // The name the project file keeps it under, so "already there" can be understood.
    const std::optional<song::SectionTypeId> id = song::makeId(newTypeName_);
    const bool taken = id && piece.shotLanguage.hasType(*id);
    kit::textRow("Saved as", id ? *id + (taken ? " (already there)" : "") : std::string("-"), taken ? kit::Tone::Warning : kit::Tone::Muted);
    const session::Gate gate = intents.empty() ? session::Gate{session::GateState::Disabled, "There is no treatment to give it", {}}
                               : !id           ? session::Gate{session::GateState::Disabled, "Give it a name", {}}
                               : taken         ? session::Gate{session::GateState::Disabled, "There is a type with this name", {}}
                                               : session::Gate::ok();
    if (kit::button("Create", {.kind = kit::ButtonKind::Primary}, gate)) {
        song::SectionType type;
        type.id = *id;
        type.name = newTypeName_;
        type.description = newTypeDescription_;
        type.category = song::SectionCategory::Custom;
        type.defaultShotIntent = intents[static_cast<std::size_t>(newTypeIntent_)]->id;
        if (auto ok = piece.shotLanguage.defineType(std::move(type)); !ok) {
            status_ = ok.error().message;
        } else {
            // Made while this section was open, so it is meant for this section.
            (void)song::setSectionType(piece.sectionTimeline, index, *id, piece.shotLanguage);
            piece.refreshSectionMarkers();
            touch();
            sectionsEdited();
            ImGui::CloseCurrentPopup();
        }
    }
    ImGui::SameLine();
    if (kit::button("Cancel")) {
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// The treatment's dials (ADR-937), for the one the section has. The project's own are changed in place, for every section
// that has it, and one drag is one step to undo; a built-in one is shown, and "Edit a copy" makes one of the project's own
// for this section. Song Mode cuts again when a drag ends, not on every frame of it.
void SequencePanel::drawTreatmentSettings(app::Engine& engine, std::size_t index) {
    seq::Sequence& piece = engine.sequence();
    const song::ShotIntent shown = piece.shotLanguage.intentFor(piece.sectionTimeline.sections[index]);
    const bool editable = treatmentEditable(piece.shotLanguage, shown.id);
    const std::size_t users = treatmentUsers(piece.sectionTimeline, piece.shotLanguage, shown.id);
    const std::string state = editable ? fmt::format("{}, used by {} section{}", shown.name, users, users == 1 ? "" : "s") : shown.name + ", built in";
    if (!kit::beginCard({.id = "treatment-settings", .title = "Treatment", .state = {.text = state}, .startsOpen = false})) {
        kit::endCard();
        return;
    }
    if (!editable && kit::button("Edit a copy", {.tooltip = "Make a copy that belongs to this project, for this section. Other sections keep the built-in one."})) {
        beginEdit(engine);
        const auto copied = copyTreatmentForSection(piece.shotLanguage, piece.sectionTimeline, index);
        if (copied) {
            commitEdit(engine, "Edit a copy of " + shown.name);
            touch();
            sectionsEdited();
        } else {
            abandonEdit();
            status_ = copied.error().message;
        }
        kit::endCard();
        return; // the section has another treatment now
    }

    song::ShotIntent draft = shown;
    const auto settle = [&](bool changed, bool continuous) {
        if (changed && editable) {
            if (!pendingEdit_) {
                beginEdit(engine);
            }
            if (auto ok = editTreatment(piece.shotLanguage, draft); !ok) {
                status_ = ok.error().message;
            }
            touch();
        }
        if ((continuous ? ImGui::IsItemDeactivatedAfterEdit() : changed) && pendingEdit_) {
            commitEdit(engine, "Treatment " + draft.name);
            sectionsEdited();
        }
    };
    if (treatmentEditing_ != shown.id) {
        treatmentEditing_ = shown.id;
        std::snprintf(treatmentName_, sizeof(treatmentName_), "%s", shown.name.c_str());
        std::snprintf(treatmentDescription_, sizeof(treatmentDescription_), "%s", shown.description.c_str());
    }
    // One of a list, where only what `fits` is offered.
    const auto choose = [&](const char* label, auto& value, auto all, auto name, auto fits, const char* tip) {
        (void)kit::fieldRow(label);
        bool changed = false;
        if (kit::beginCombo((std::string("##") + label).c_str(), name(value))) {
            for (const auto v : all) {
                if (fits(v) && ImGui::Selectable(name(v), v == value) && v != value) {
                    value = v;
                    changed = true;
                }
            }
            ImGui::EndCombo();
        }
        kit::rowTip(tip);
        settle(changed, false);
    };
    const auto any = [](auto) { return true; };
    ImGui::BeginDisabled(!editable);
    const std::array<float, 2> halves{1.0f, 1.0f};
    const bool two = ImGui::GetContentRegionAvail().x >= kMiddle;
    const bool table = two && kit::beginColumns("##dials", halves);
    (void)kit::fieldRow("Name");
    const bool renamed = ImGui::InputText("##treatment-name", treatmentName_, sizeof(treatmentName_));
    if (renamed) {
        draft.name = treatmentName_;
    }
    settle(renamed && !draft.name.empty(), true);
    (void)kit::fieldRow("What it is");
    const bool described = ImGui::InputText("##treatment-description", treatmentDescription_, sizeof(treatmentDescription_));
    if (described) {
        draft.description = treatmentDescription_;
    }
    settle(described, true);
    const std::span<const TreatmentDial> dials = treatmentDials();
    for (std::size_t i = 0; i < dials.size(); ++i) {
        const TreatmentDial& dial = dials[i];
        if (table && i == dials.size() / 2) {
            kit::nextColumn();
        }
        ImGui::PushID(dial.key);
        switch (dial.kind) {
        case TreatmentDialKind::Amount: {
            (void)kit::fieldRow(dial.label);
            const bool changed = kit::slider("##amount", &(draft.*dial.amount), 0.0f, 1.0f, "%.2f");
            kit::rowTip(dial.tip);
            settle(changed, true);
            break;
        }
        case TreatmentDialKind::Focus: choose(dial.label, draft.focus, song::allSubjectFocuses(), focusLabel, any, dial.tip); break;
        case TreatmentDialKind::Framing:
            choose("Tightest shot", draft.framing.tightest, song::allFramings(), framingLabel, [&](song::Framing f) { return f <= draft.framing.widest; }, dial.tip);
            choose("Widest shot", draft.framing.widest, song::allFramings(), framingLabel, [&](song::Framing f) { return f >= draft.framing.tightest; }, dial.tip);
            break;
        case TreatmentDialKind::Cameras: {
            int fewest = draft.cameras.fewest;
            int most = draft.cameras.most;
            (void)kit::fieldRow("Fewest cameras");
            const bool a = kit::number("##fewest", &fewest, 1, 8);
            kit::rowTip(dial.tip);
            if (a) {
                draft.cameras.fewest = fewest;
                draft.cameras.most = most > 0 ? std::max(most, fewest) : most;
            }
            settle(a, true);
            (void)kit::fieldRow("Most cameras");
            const bool b = kit::number("##most", &most, 0, 8, most <= 0 ? "all" : "%d");
            kit::rowTip(dial.tip);
            if (b) {
                draft.cameras.most = most > 0 ? std::max(most, draft.cameras.fewest) : 0;
            }
            settle(b, true);
            break;
        }
        case TreatmentDialKind::Arc: choose(dial.label, draft.arc, song::allArcs(), arcLabel, any, dial.tip); break;
        }
        ImGui::PopID();
    }
    if (table) {
        kit::endColumns();
    }
    ImGui::EndDisabled();
    kit::endCard();
}

// ---- the piece's performers and scenes -----------------------------------------------------------------------------------

// The performer rules (ADR-216): on which kind of section, who does what. Everything that can be chosen is a list of what
// this scene has, so a rule cannot name what is not there.
void SequencePanel::drawPerformerRules(app::Engine& engine) {
    seq::Sequence& piece = engine.sequence();
    const std::size_t rules = piece.sectionPerformance.entries.size();
    kit::Card card{.id = "Performers", .title = "Performers", .state = {.text = rules == 0 ? "No rules" : rules == 1 ? "1 rule" : fmt::format("{} rules", rules)},
                   .startsOpen = rules != 0};
    if (!kit::beginCard(card)) {
        kit::endCard();
        return;
    }
    scene::Composition* composition = engine.composition();
    std::vector<const char*> people;
    if (composition != nullptr) {
        for (const auto& entity : composition->entityWorld().entities()) {
            people.push_back(entity->name().c_str());
        }
    }
    static constexpr const char* kVerbs[] = {"wait", "move", "face", "pose", "interact", "equip", "unequip", "set"};
    static constexpr const char* kVerbNames[] = {"Waits", "Moves to", "Faces", "Poses", "Interacts with", "Takes", "Puts away", "Sets"};
    const auto sections = signals::allMusicalSections();
    std::vector<const char*> kinds;
    kinds.reserve(sections.size());
    for (const signals::MusicalSection kind : sections) {
        kinds.push_back(signals::musicalSectionName(kind));
    }
    const auto indexOf = [](const std::vector<const char*>& list, std::string_view value) {
        const auto at = std::find_if(list.begin(), list.end(), [&](const char* s) { return value == s; });
        return at == list.end() ? 0 : static_cast<int>(at - list.begin());
    };

    int removeAt = -1;
    for (std::size_t i = 0; i < piece.sectionPerformance.entries.size() && !people.empty(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        seq::SectionPerformanceEntry& entry = piece.sectionPerformance.entries[i];
        const float part = std::clamp((beforeMark() - 3.0f * kit::metrics().itemSpacingX) / 4.0f, 60.0f, 220.0f);
        int section = indexOf(kinds, signals::musicalSectionName(entry.kind));
        ImGui::SetNextItemWidth(part);
        if (kit::combo("##section", &section, kinds.data(), static_cast<int>(kinds.size()))) {
            entry.kind = sections[static_cast<std::size_t>(section)];
            touch();
        }
        ImGui::SameLine();
        int subject = indexOf(people, entry.direction.subject);
        ImGui::SetNextItemWidth(part);
        if (kit::combo("##subject", &subject, people.data(), static_cast<int>(people.size()))) {
            entry.direction.subject = people[static_cast<std::size_t>(subject)];
            touch();
        }
        ImGui::SameLine();
        int verb = indexOf({std::begin(kVerbs), std::end(kVerbs)}, entry.direction.verb);
        ImGui::SetNextItemWidth(part);
        if (kit::combo("##verb", &verb, kVerbNames, IM_ARRAYSIZE(kVerbNames))) {
            entry.direction.verb = kVerbs[verb];
            entry.direction.argument.clear(); // it meant something else for the verb before
            touch();
        }
        ImGui::SameLine();
        // What the verb is about: someone for a move or a look, one of this character's own movements for a pose.
        const std::string& v = entry.direction.verb;
        ImGui::SetNextItemWidth(part);
        if (v == "move" || v == "face") {
            int target = indexOf(people, entry.direction.argument);
            if (kit::combo("##argument", &target, people.data(), static_cast<int>(people.size()))) {
                entry.direction.argument = people[static_cast<std::size_t>(target)];
                touch();
            }
        } else if (v == "pose") {
            std::vector<const char*> activities;
            if (const entity::Entity* e = composition->entityWorld().find(entry.direction.subject)) {
                for (const auto& named : e->desc().clips) {
                    activities.push_back(named.first.c_str());
                }
            }
            int activity = indexOf(activities, entry.direction.argument);
            ImGui::BeginDisabled(activities.empty());
            const char* none = "No movements";
            if (kit::combo("##argument", &activity, activities.empty() ? &none : activities.data(), std::max(1, static_cast<int>(activities.size()))) && !activities.empty()) {
                entry.direction.argument = activities[static_cast<std::size_t>(activity)];
                touch();
            }
            ImGui::EndDisabled();
        } else {
            char buffer[96];
            std::snprintf(buffer, sizeof(buffer), "%s", entry.direction.argument.c_str());
            ImGui::BeginDisabled(v == "wait");
            if (ImGui::InputText("##argument", buffer, sizeof(buffer))) {
                entry.direction.argument = buffer;
                touch();
            }
            ImGui::EndDisabled();
        }
        ImGui::SameLine();
        if (removeMark("Remove this rule")) {
            removeAt = static_cast<int>(i);
        }
        ImGui::PopID();
    }
    if (removeAt >= 0) {
        piece.sectionPerformance.entries.erase(piece.sectionPerformance.entries.begin() + removeAt);
        touch();
    }
    const session::Gate gate = composition == nullptr ? session::Gate{session::GateState::Disabled, "No scene is open", {}}
                               : people.empty()       ? session::Gate{session::GateState::Disabled, "This scene has no characters", {}}
                                                      : session::Gate::ok();
    if (kit::button("Rule", {.icon = kit::icon::kAdd, .tooltip = "What a character does when a kind of section starts"}, gate)) {
        seq::SectionPerformanceEntry entry;
        entry.kind = sections.front();
        entry.direction.subject = people.front();
        entry.direction.verb = "pose";
        piece.sectionPerformance.entries.push_back(std::move(entry));
        touch();
    }
    kit::endCard();
}

// The scenes a shot can cut to: each is an object that is shown while its shots play.
void SequencePanel::drawSceneSlots(app::Engine& engine) {
    seq::Sequence& piece = engine.sequence();
    if (!kit::beginCard({.id = "Scenes", .title = "Scenes", .state = {.text = fmt::format("{}", piece.scenes.size())}, .startsOpen = false})) {
        kit::endCard();
        return;
    }
    scene::Composition* composition = engine.composition();
    for (std::size_t i = 0; i < piece.scenes.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        seq::SceneSlot& slot = piece.scenes[i];
        const auto field = [&](const char* id, const char* hint, std::string& value, float width) {
            char buffer[96];
            std::snprintf(buffer, sizeof(buffer), "%s", value.c_str());
            ImGui::SetNextItemWidth(width);
            if (ImGui::InputTextWithHint(id, hint, buffer, sizeof(buffer))) {
                value = buffer;
                touch();
            }
        };
        const bool exists = composition != nullptr && composition->findNode(slot.nodeName()) != nullptr;
        const float part = std::min(260.0f, (beforeMark() - 130.0f - 2.0f * kit::metrics().itemSpacingX) * 0.5f);
        field("##id", "Name", slot.id, part);
        ImGui::SameLine();
        field("##node", "Object", slot.node, part);
        ImGui::SameLine();
        kit::words(exists ? "In the scene" : "No such object", exists ? 0 : palette().warning);
        ImGui::SameLine();
        const bool gone = removeMark("Remove this scene from the list");
        ImGui::PopID();
        if (gone) {
            piece.scenes.erase(piece.scenes.begin() + static_cast<std::ptrdiff_t>(i));
            touch();
            break;
        }
    }
    if (kit::button("Scene", {.icon = kit::icon::kAdd})) {
        piece.scenes.push_back(seq::SceneSlot{.id = fmt::format("scene{}", piece.scenes.size() + 1)});
        touch();
    }
    kit::endCard();
}

// ---- a shot ---------------------------------------------------------------------------------------------------------------

// What the chosen kind of moving camera reads, and nothing else: a chase has no radius.
void SequencePanel::drawBehaviorInspector(app::Engine& engine, seq::Shot& shot) {
    const seq::Sequence& piece = engine.sequence();
    seq::CameraBehavior& b = shot.camera.behavior;
    bool changed = false;
    {
        // Not the presets: changing it here keeps the offsets that were set.
        int kind = static_cast<int>(b.kind);
        const char* kinds[] = {"Chase", "Orbit", "Their eyes"};
        if (pickRow("Follows by", &kind, kinds, IM_ARRAYSIZE(kinds))) {
            b.kind = static_cast<seq::CameraBehaviorKind>(kind);
            changed = true;
        }
    }
    changed |= performerRow("Performer", piece, b.actor);
    if (b.actor.empty()) {
        kit::cardNote(kit::Tone::Warning, "This camera needs a performer to follow.");
    }
    constexpr float kOff = 200.0f;
    switch (b.kind) {
    case seq::CameraBehaviorKind::Chase: {
        changed |= numberRow("Behind", &b.offset.z, 0.1f, -kOff, kOff, "%.2f m", "Below zero is behind the performer, above it in front.");
        changed |= numberRow("Above", &b.offset.y, 0.1f, -kOff, kOff, "%.2f m");
        changed |= numberRow("Sideways", &b.offset.x, 0.1f, -kOff, kOff, "%.2f m", "Above zero is the performer's right.");
        changed |= kit::checkRow("Turns along", &b.actorSpace, "On: behind stays behind when the performer turns. Off: the camera keeps its side while they turn.");
        changed |= secondsRow("Delay", &b.lagSeconds, 0.01f, 0.0f, 5.0f, "Stand where the performer was, this long ago. The same when you go to a moment as when you play to it.");
        break;
    }
    case seq::CameraBehaviorKind::Orbit:
        changed |= numberRow("Radius", &b.radius, 0.1f, 0.1f, 1000.0f, "%.2f m");
        changed |= numberRow("Height", &b.height, 0.1f, -kOff, kOff, "%.2f m");
        changed |= numberRow("From angle", &b.startDegrees, 1.0f, -1440.0f, 1440.0f, "%.0f deg");
        changed |= numberRow("To angle", &b.endDegrees, 1.0f, -1440.0f, 1440.0f, "%.0f deg", "How far it goes round in the shot. A full circle is 360 degrees more than the start.");
        changed |= kit::checkRow("Soft ends", &b.easeInOut);
        break;
    case seq::CameraBehaviorKind::Pov:
        changed |= numberRow("Eye height", &b.eyeOffset.y, 0.05f, -10.0f, 20.0f, "%.2f m");
        changed |= numberRow("Forward", &b.eyeOffset.z, 0.05f, -10.0f, 10.0f, "%.2f m");
        changed |= numberRow("Sideways", &b.eyeOffset.x, 0.05f, -10.0f, 10.0f, "%.2f m");
        break;
    }
    {
        int aim = static_cast<int>(b.aim);
        const char* aims[] = {"The performer", "Where they are going", "A fixed point"};
        if (pickRow("Aims at", &aim, aims, IM_ARRAYSIZE(aims))) {
            b.aim = static_cast<seq::CameraAim>(aim);
            changed = true;
        }
        changed |= b.aim == seq::CameraAim::Custom ? placeRow("Point", &b.aimPoint.x, 0.1f) : placeRow("Aim offset", &b.aimOffset.x, 0.05f);
        changed |= secondsRow("Looks ahead", &b.lookAheadSeconds, 0.01f, 0.0f, 5.0f, "Aim at where the performer will be, this far ahead.");
    }
    changed |= numberRow("Off the ground", &b.clearance, 0.05f, 0.0f, 50.0f, "%.2f m", "Keep the camera at least this far above the ground, not above trees or rocks. 0 leaves it alone.");
    if (changed) {
        touch();
    }
}

void SequencePanel::drawShotInspector(app::Engine& engine, seq::Shot& shot) {
    const auto shotCard = [&] {
        if (kit::beginCard({.id = "Shot", .title = "Shot", .state = {.text = shot.name}})) {
            drawShotFields(engine, shot);
        }
        kit::endCard();
    };
    const auto cameraCard = [&] {
        const char* kinds[] = {"As before", "Move", "Keys", "Follows"};
        if (kit::beginCard({.id = "Camera", .title = "Camera", .state = {.text = kinds[std::clamp(static_cast<int>(shot.camera.kind), 0, 3)]}})) {
            drawShotCamera(engine, shot);
        }
        kit::endCard();
    };
    const auto endsCard = [&] {
        const auto name = [](seq::TransitionKind k) { return k == seq::TransitionKind::Cut ? "cut" : "fade"; };
        std::string state = std::string(name(shot.in.kind)) + ", " + name(shot.out.kind);
        state[0] = state[0] == 'c' ? 'C' : 'F';
        if (kit::beginCard({.id = "In and out", .title = "In and out", .state = {.text = state}})) {
            drawShotEnds(engine, shot);
        }
        kit::endCard();
    };
    if (shot.camera.kind == seq::CameraKind::Keys) { // a list of places needs the width
        cards("##shot", 2, [&](int i) { i == 0 ? shotCard() : endsCard(); });
        cameraCard();
        return;
    }
    cards("##shot", 3, [&](int i) { i == 0 ? shotCard() : i == 1 ? cameraCard() : endsCard(); });
}

void SequencePanel::drawShotFields(app::Engine& engine, seq::Shot& shot) {
    const seq::Sequence& piece = engine.sequence();
    bool changed = textField("Name", shot.name);
    if (secondsRow("Start", &shot.startSeconds, 0.05f, 0.0f, kFar)) {
        shot.startSeconds = snap(engine, shot.startSeconds);
        changed = true;
    }
    ImGui::SameLine();
    if (kit::button("Go to", {.tooltip = "Move the playhead to the start of this shot"})) {
        engine.seekSeconds(shot.startSeconds);
    }
    if (secondsRow("Length", &shot.durationSeconds, 0.05f, 0.25f, kFar)) {
        shot.durationSeconds = std::max(0.25, shot.durationSeconds);
        changed = true;
    }
    ImGui::SameLine();
    kit::words("to " + clock(shot.endSeconds()));
    std::vector<const char*> names{"As the shot before"};
    int current = 0;
    for (std::size_t i = 0; i < piece.scenes.size(); ++i) {
        names.push_back(piece.scenes[i].id.c_str());
        if (piece.scenes[i].id == shot.scene) {
            current = static_cast<int>(i) + 1;
        }
    }
    if (pickRow("Scene", &current, names.data(), static_cast<int>(names.size()))) {
        shot.scene = current == 0 ? std::string{} : piece.scenes[static_cast<std::size_t>(current - 1)].id;
        changed = true;
    }
    if (changed) {
        touch();
    }
}

void SequencePanel::drawShotEnds(app::Engine& engine, seq::Shot& shot) {
    const seq::Sequence& piece = engine.sequence();
    const char* kinds[] = {"Cut", "Fade in", "Fade out"};
    const auto end = [&](const char* label, seq::Transition& t) {
        ImGui::PushID(label);
        int kind = static_cast<int>(t.kind);
        (void)kit::fieldRow(label, -(kTime + kit::metrics().itemSpacingX));
        if (kit::combo("##kind", &kind, kinds, IM_ARRAYSIZE(kinds))) {
            t.kind = static_cast<seq::TransitionKind>(kind);
            touch();
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(t.kind == seq::TransitionKind::Cut);
        auto seconds = static_cast<float>(t.seconds);
        if (kit::number("##length", &seconds, 0.0f, 10.0f, "%.2f s", kTime, 0.02f)) {
            t.seconds = static_cast<double>(seconds);
            touch();
        }
        ImGui::EndDisabled();
        ImGui::PopID();
    };
    end("In", shot.in);
    end("Out", shot.out);
    ImGui::BeginDisabled(shot.camera.kind == seq::CameraKind::Inherit);
    bool changed = performerRow("Look at", piece, shot.camera.lookAtActor);
    ImGui::BeginDisabled(shot.camera.lookAtActor.empty());
    changed |= numberRow("Eye height", &shot.camera.lookAtHeight, 0.05f, 0.0f, 100.0f, "%.2f m");
    changed |= kit::sliderRow("How much", &shot.camera.lookAtWeight, 0.0f, 1.0f, "%.2f", "How far the camera turns to them. 0 leaves it as it was.");
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (changed) {
        touch();
    }
}

void SequencePanel::drawShotCamera(app::Engine& engine, seq::Shot& shot) {
    const seq::Sequence& piece = engine.sequence();
    int kind = static_cast<int>(shot.camera.kind);
    const char* kinds[] = {"As the shot before", "Move", "Keys", "Follow a performer"};
    if (pickRow("Kind", &kind, kinds, IM_ARRAYSIZE(kinds))) {
        shot.camera.kind = static_cast<seq::CameraKind>(kind);
        touch();
    }
    if (shot.camera.kind == seq::CameraKind::Move) {
        seq::CameraKind now = shot.camera.kind;
        (void)kit::fieldRow("Start from");
        if (kit::beginCombo("##preset", "A preset...")) {
            for (const seq::CameraPreset preset : seq::allCameraPresets()) {
                if (!ImGui::Selectable(seq::cameraPresetName(preset))) {
                    continue;
                }
                app::FocalTarget subject;
                subject.radius = std::max(shot.camera.move.subject.radius, 1.0f);
                subject.position = shot.camera.move.subject.position;
                subject.name = shot.camera.move.subject.name;
                if (const seq::Actor* actor = piece.actorNamed(shot.camera.lookAtActor)) {
                    subject.position = actor->positionAt(shot.startSeconds);
                    subject.name = actor->id;
                }
                const std::string keepLookAt = shot.camera.lookAtActor;
                shot.camera = seq::cameraFromPreset(preset, subject);
                shot.camera.lookAtActor = keepLookAt;
                // A camera that follows needs someone to follow, and the shot usually says who already.
                if (shot.camera.kind == seq::CameraKind::Behavior && shot.camera.behavior.actor.empty()) {
                    shot.camera.behavior.actor = !keepLookAt.empty() ? keepLookAt : (piece.actors.empty() ? std::string{} : piece.actors.front().id);
                }
                touch();
            }
            ImGui::EndCombo();
        }
        if (shot.camera.kind != now) {
            return; // the next frame draws what it has now
        }
        bool changed = false;
        float ends[2] = {shot.camera.move.startDistance, shot.camera.move.endDistance};
        if (placeRow("From, to", ends, 0.1f, 2, "%.2fx", 0.1f, kFar)) {
            shot.camera.move.startDistance = ends[0];
            shot.camera.move.endDistance = ends[1];
            changed = true;
        }
        kit::rowTip("How far the camera is from what it looks at, at the start and at the end, in multiples of its radius.");
        changed |= placeRow("Subject", &shot.camera.move.subject.position.x, 0.1f);
        changed |= numberRow("Its radius", &shot.camera.move.subject.radius, 0.1f, 0.1f, 10000.0f, "%.2f m");
        changed |= numberRow("Focal length", &shot.camera.move.composition.focalLength, 0.5f, 8.0f, 400.0f, "%.1f mm");
        // The shot keeps a start and an end angle; what a person sets is how far it travels between them, in degrees.
        float drift = glm::degrees(shot.camera.move.endAzimuth - shot.camera.move.startAzimuth);
        if (numberRow("Goes round", &drift, 0.25f, -360.0f, 360.0f, "%.1f deg", "How far the camera goes round the subject in the shot. 0 holds it still; it can still turn to a performer.")) {
            shot.camera.move.endAzimuth = shot.camera.move.startAzimuth + glm::radians(drift);
            changed = true;
        }
        if (changed) {
            touch();
        }
    } else if (shot.camera.kind == seq::CameraKind::Behavior) {
        drawBehaviorInspector(engine, shot);
    } else if (shot.camera.kind == seq::CameraKind::Keys) {
        if (!shot.camera.keys.empty() &&
            ImGui::BeginTable("##keys", 4, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX)) {
            ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthFixed, kTime);
            ImGui::TableSetupColumn("Place", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("Looks at", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("##remove", ImGuiTableColumnFlags_WidthFixed, kit::metrics().fieldHeight);
            kit::headersRow();
            for (std::size_t i = 0; i < shot.camera.keys.size(); ++i) {
                ImGui::PushID(static_cast<int>(i));
                seq::CameraKey& key = shot.camera.keys[i];
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                auto t = static_cast<float>(key.timeSeconds);
                if (kit::number("##t", &t, 0.0f, static_cast<float>(shot.durationSeconds), "%.2f s", kTime, 0.02f)) {
                    key.timeSeconds = static_cast<double>(t);
                    touch();
                }
                ImGui::TableNextColumn();
                ImGui::SetNextItemWidth(-1.0f);
                if (kit::numbers("##pos", &key.position.x, 3, -kFar, kFar, "%.2f", 0.1f)) {
                    touch();
                }
                ImGui::TableNextColumn();
                ImGui::SetNextItemWidth(-1.0f);
                if (kit::numbers("##aim", &key.target.x, 3, -kFar, kFar, "%.2f", 0.1f)) {
                    touch();
                }
                ImGui::TableNextColumn();
                const bool gone = removeMark("Remove this key");
                ImGui::PopID();
                if (gone) {
                    shot.camera.keys.erase(shot.camera.keys.begin() + static_cast<std::ptrdiff_t>(i));
                    touch();
                    break;
                }
            }
            ImGui::EndTable();
        }
        if (kit::button("Key from the picture", {.icon = kit::icon::kAdd, .tooltip = "Keep where the camera is now, at the playhead"})) {
            seq::CameraKey key;
            key.timeSeconds = std::clamp(engine.timelineClock().seconds - shot.startSeconds, 0.0, shot.durationSeconds);
            key.position = engine.scene().camera.position;
            key.target = engine.scene().camera.target;
            shot.camera.keys.push_back(key);
            std::stable_sort(shot.camera.keys.begin(), shot.camera.keys.end(),
                             [](const seq::CameraKey& a, const seq::CameraKey& b) { return a.timeSeconds < b.timeSeconds; });
            touch();
        }
    }
    if (shot.camera.kind == seq::CameraKind::Move || shot.camera.kind == seq::CameraKind::Behavior) {
        (void)kit::fieldRow("Steps");
        if (kit::number("##samples", &shot.camera.samples, 2, 256, "%d", kTime + 14.0f)) {
            touch();
        }
        kit::rowTip("How many camera keys this shot is made into. A camera that follows someone needs more than a simple move.");
    }
}

// ---- an actor -------------------------------------------------------------------------------------------------------------

void SequencePanel::drawActorInspector(app::Engine& engine, seq::Actor& actor, bool locked) {
    scene::Composition* composition = engine.composition();
    const scene::CompositionNode* driven = composition != nullptr ? composition->findNode(actor.nodeName()) : nullptr;
    // The movements its object has, so none can be named that it does not have.
    std::vector<std::string> states;
    if (driven != nullptr) {
        for (const scene::RigId id : driven->rigs) {
            if (id < engine.scene().rigs.size()) {
                for (const scene::AnimationState& state : engine.scene().rigs[id].player.states()) {
                    if (std::find(states.begin(), states.end(), state.name) == states.end()) {
                        states.push_back(state.name);
                    }
                }
            }
        }
    }
    constexpr ImGuiTableFlags kTable = ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp;
    const float side = kit::metrics().fieldHeight;
    cards("##actor", 2, [&](int which) {
        if (which == 0) {
            if (kit::beginCard({.id = "Actor", .title = "Actor", .state = {.text = actor.id}, .locked = locked})) {
                if (textField("Object", actor.node)) {
                    touch();
                }
                if (driven == nullptr) {
                    kit::cardNote(kit::Tone::Warning, fmt::format("There is no object called {} in this scene.", actor.nodeName()));
                }
                if (!actor.keys.empty() && ImGui::BeginTable("##places", 3, kTable)) {
                    ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthFixed, kTime);
                    ImGui::TableSetupColumn("Place", ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableSetupColumn("##remove", ImGuiTableColumnFlags_WidthFixed, side);
                    kit::headersRow();
                    for (std::size_t i = 0; i < actor.keys.size(); ++i) {
                        ImGui::PushID(static_cast<int>(i));
                        seq::ActorKey& key = actor.keys[i];
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn();
                        auto t = static_cast<float>(key.timeSeconds);
                        if (kit::number("##t", &t, 0.0f, kFar, "%.2f s", kTime, 0.05f)) {
                            key.timeSeconds = static_cast<double>(t);
                            touch();
                        }
                        ImGui::TableNextColumn();
                        ImGui::SetNextItemWidth(-1.0f);
                        if (kit::numbers("##at", &key.position.x, 3, -kFar, kFar, "%.2f", 0.1f)) {
                            touch();
                        }
                        ImGui::TableNextColumn();
                        const bool gone = removeMark("Remove this place");
                        ImGui::PopID();
                        if (gone) {
                            actor.keys.erase(actor.keys.begin() + static_cast<std::ptrdiff_t>(i));
                            touch();
                            break;
                        }
                    }
                    ImGui::EndTable();
                }
                if (kit::button("Key here", {.icon = kit::icon::kAdd, .tooltip = "Keep where it is now, at the playhead"})) {
                    seq::ActorKey key;
                    key.timeSeconds = engine.timelineClock().seconds;
                    key.position = driven != nullptr ? driven->transform.position : glm::vec3(0.0f);
                    actor.keys.push_back(key);
                    std::stable_sort(actor.keys.begin(), actor.keys.end(), [](const seq::ActorKey& a, const seq::ActorKey& b) { return a.timeSeconds < b.timeSeconds; });
                    touch();
                }
            }
            kit::endCard();
            return;
        }
        if (kit::beginCard({.id = "Movements", .title = "Movements", .state = {.text = fmt::format("{}", actor.clips.size())}, .locked = locked})) {
            if (!actor.clips.empty() && ImGui::BeginTable("##movements", 5, kTable)) {
                ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthFixed, kTime);
                ImGui::TableSetupColumn("Movement", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("Speed", ImGuiTableColumnFlags_WidthFixed, 70.0f);
                ImGui::TableSetupColumn("On the ground", ImGuiTableColumnFlags_WidthFixed, 112.0f);
                ImGui::TableSetupColumn("##remove", ImGuiTableColumnFlags_WidthFixed, side);
                kit::headersRow();
                for (std::size_t i = 0; i < actor.clips.size(); ++i) {
                    ImGui::PushID(static_cast<int>(i));
                    seq::ClipCue& cue = actor.clips[i];
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    auto t = static_cast<float>(cue.timeSeconds);
                    if (kit::number("##t", &t, 0.0f, kFar, "%.2f s", kTime, 0.05f)) {
                        cue.timeSeconds = snap(engine, static_cast<double>(t));
                        touch();
                    }
                    ImGui::TableNextColumn();
                    ImGui::SetNextItemWidth(-1.0f);
                    if (states.empty()) {
                        char name[64];
                        std::snprintf(name, sizeof(name), "%s", cue.clip.c_str());
                        if (ImGui::InputText("##clip", name, sizeof(name))) {
                            cue.clip = name;
                            touch();
                        }
                    } else {
                        std::vector<const char*> names;
                        names.reserve(states.size());
                        int current = 0;
                        for (std::size_t s = 0; s < states.size(); ++s) {
                            names.push_back(states[s].c_str());
                            if (states[s] == cue.clip) {
                                current = static_cast<int>(s);
                            }
                        }
                        if (kit::combo("##clip", &current, names.data(), static_cast<int>(names.size()))) {
                            cue.clip = states[static_cast<std::size_t>(current)];
                            touch();
                        }
                    }
                    ImGui::TableNextColumn();
                    if (kit::number("##rate", &cue.speed, 0.05f, 4.0f, "%.2fx", 70.0f, 0.01f)) {
                        touch();
                    }
                    ImGui::TableNextColumn();
                    ImGui::SetNextItemWidth(-1.0f);
                    const char* const adjusts[] = {"Fit", "Height", "Final"};
                    auto adjust = static_cast<int>(cue.adjust);
                    if (kit::combo("##adjust", &adjust, adjusts, 3)) {
                        cue.adjust = static_cast<seq::PoseAdjust>(adjust);
                        touch();
                    }
                    if (ImGui::IsItemHovered()) {
                        ui::tooltip("Fit: the scene fits the clip to the ground and adds its own movement.\n"
                                          "Height: only the feet follow the height of the ground.\n"
                                          "Final: the clip plays exactly as it was made.");
                    }
                    ImGui::TableNextColumn();
                    const bool gone = removeMark("Remove this movement");
                    ImGui::PopID();
                    if (gone) {
                        actor.clips.erase(actor.clips.begin() + static_cast<std::ptrdiff_t>(i));
                        touch();
                        break;
                    }
                }
                ImGui::EndTable();
            }
            if (kit::button("Cue here", {.icon = kit::icon::kAdd, .tooltip = "Start a movement at the playhead"})) {
                seq::ClipCue cue;
                cue.timeSeconds = snap(engine, engine.timelineClock().seconds);
                cue.clip = states.empty() ? std::string("Idle") : states.front();
                actor.clips.push_back(cue);
                std::stable_sort(actor.clips.begin(), actor.clips.end(), [](const seq::ClipCue& a, const seq::ClipCue& b) { return a.timeSeconds < b.timeSeconds; });
                touch();
            }
        }
        kit::endCard();
    });
}

// ---- a lyric or a graphic ----------------------------------------------------------------------------------------------------

void SequencePanel::drawOverlayInspector(app::Engine& engine, seq::OverlayCue& cue) {
    cards("##overlay", 2, [&](int which) {
        bool changed = false;
        if (which == 0) {
            if (kit::beginCard({.id = "Words", .title = cue.kind == seq::OverlayKind::Shape ? "Graphic" : "Lyric", .state = {.text = cue.id}})) {
                std::strncpy(textBuffer_, cue.content.c_str(), sizeof(textBuffer_) - 1);
                textBuffer_[sizeof(textBuffer_) - 1] = '\0';
                if (ImGui::InputTextMultiline("##text", textBuffer_, sizeof(textBuffer_), ImVec2(-1.0f, ImGui::GetTextLineHeight() * 3.0f + 14.0f))) {
                    cue.content = textBuffer_;
                    changed = true;
                }
                if (cue.kind == seq::OverlayKind::Text) {
                    std::vector<const char*> styles;
                    int current = 0;
                    const auto names = seq::overlayStyleNames();
                    for (std::size_t i = 0; i < names.size(); ++i) {
                        styles.push_back(names[i].data());
                        if (names[i] == cue.style) {
                            current = static_cast<int>(i);
                        }
                    }
                    if (pickRow("Style", &current, styles.data(), static_cast<int>(styles.size()))) {
                        cue.style = names[static_cast<std::size_t>(current)];
                        changed = true;
                    }
                }
                (void)kit::fieldRow("Colour");
                changed |= kit::colour("##colour", &cue.color.r);
            }
            kit::endCard();
        } else {
            if (kit::beginCard({.id = "Place", .title = "Time and place", .state = {.text = clock(cue.startSeconds) + " to " + clock(cue.endSeconds)}})) {
                if (secondsRow("Start", &cue.startSeconds, 0.02f, 0.0f, kFar)) {
                    cue.startSeconds = snap(engine, cue.startSeconds);
                    changed = true;
                }
                if (secondsRow("End", &cue.endSeconds, 0.02f, 0.0f, kFar)) {
                    cue.endSeconds = std::max(cue.startSeconds + 0.1, snap(engine, cue.endSeconds));
                    changed = true;
                }
                changed |= placeRow("Across, up", &cue.anchor.x, 0.005f, 2, "%.3f", -1.0f, 2.0f);
                changed |= numberRow("Size", &cue.size, 0.01f, 0.05f, 10.0f, "%.2f");
                int preset = static_cast<int>(cue.preset);
                const char* presets[] = {"None", "Fade in", "Fade out", "Fade in and out", "Pop", "Slide up", "Slide down"};
                if (pickRow("Movement", &preset, presets, IM_ARRAYSIZE(presets))) {
                    cue.preset = static_cast<seq::OverlayPreset>(preset);
                    changed = true;
                }
                (void)kit::fieldRow("Order");
                changed |= kit::number("##order", &cue.order, -100, 100, "%d", kTime + 14.0f);
                kit::rowTip("The lower one is drawn first, under what is above it.");
            }
            kit::endCard();
        }
        if (changed) {
            touch();
        }
    });
}

} // namespace avgen::ui
