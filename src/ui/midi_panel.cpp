#include "ui/live_tempo_row.hpp"
#include "ui/midi_panel.hpp"

#include "app/engine.hpp"
#include "control/midi_source_choice.hpp"
#include "control/midi.hpp"
#include "control/midi_mapper.hpp"
#include "control/midi_rig.hpp"
#include "params/parameter.hpp"
#include "ui/help_panel.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/ui_logic.hpp"

#include <fmt/format.h>
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/kit/menu.hpp"
#include "ui/kit/controls.hpp"

#include <imgui.h>
#include <imgui_internal.h> // where a row of a table starts

#include <algorithm>
#include <cctype>
#include <array>
#include <cmath>
#include <span>
#include <unordered_map>

namespace avgen::ui {

namespace {

using control::MidiBindKind;
using control::MidiBinding;
using control::MidiMappingState;
using control::MidiScope;

ImVec4 colour(ImU32 c) {
    return ImGui::ColorConvertU32ToFloat4(c);
}

bool containsNoCase(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) {
        return true;
    }
    const auto it = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(), [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
    });
    return it != haystack.end();
}

// A device as the person knows it. Two connected devices with the same name are numbered, because a name alone does
// not say which of two identical keyboards a mapping listens to.
std::string slotLabel(const std::vector<control::MidiDeviceSlot>& devices, std::size_t slot) {
    if (slot >= devices.size()) {
        return "(no device)";
    }
    // Numbered only among CONNECTED devices: a slot left behind by a device that came back under another id is not a
    // second keyboard.
    int same = 0;
    int index = 0;
    for (std::size_t i = 0; i < devices.size(); ++i) {
        if (devices[i].name == devices[slot].name && devices[i].connected) {
            ++same;
            if (i <= slot) {
                ++index;
            }
        }
    }
    return same > 1 && devices[slot].connected ? fmt::format("{} ({})", devices[slot].name, index) : devices[slot].name;
}

std::string deviceLabel(const MidiBinding& b) {
    if (!b.device.empty()) {
        return b.deviceName.empty() ? b.device : b.deviceName;
    }
    if (b.source.empty() || b.source == "*") {
        return "Any device";
    }
    return fmt::format("\"{}\"", b.source);
}

std::string channelLabel(int channel) {
    return channel < 0 ? std::string("Any") : std::to_string(channel + 1);
}

std::string destinationLabel(const control::BindingTarget& t) {
    std::string out;
    if (t.action != control::MidiAction::None) { // ADR-1705
        return control::midiActionLabel(t.action);
    }
    if (!t.signal.empty()) {
        out = "control." + t.signal;
    }
    if (!t.parameter.empty()) {
        if (!out.empty()) {
            out += " + ";
        }
        out += t.parameter;
        if (t.component >= 0) {
            out += fmt::format("[{}]", t.component);
        }
    }
    return out.empty() ? std::string("Nothing") : out;
}

std::string behaviourLabel(const MidiBinding& b) {
    std::string out;
    if (b.target.action != control::MidiAction::None) {
        return "Press"; // ADR-1705: a rising edge fires it
    }
    const auto range = fmt::format("{:.3g} to {:.3g}", static_cast<double>(b.target.min), static_cast<double>(b.target.max));
    switch (b.kind) {
    case MidiBindKind::Note:
        out = range + (b.toggle ? ", each press flips it" : ", while held");
        if (b.velocity && !b.toggle) out += ", by how hard";
        break;
    case MidiBindKind::NoteEvent:
        out = b.velocity ? "Trigger, by how hard" : "Trigger";
        break;
    case MidiBindKind::Program:
        out = b.number >= 0 ? "Trigger" : range;
        break;
    default:
        out = range;
        if (b.encoder != control::MidiEncoder::Absolute) out += ", in steps";
        break;
    }
    if (b.invert) out += ", turned round";
    if (b.curve != control::MidiCurve::Linear) out += ", curved";
    if (b.smoothMs > 0.0f) out += fmt::format(", smooth {:.0f} ms", static_cast<double>(b.smoothMs));
    if (b.pickup) out += ", picks up";
    return out;
}

// Where a mapping is kept, in the words of the switch that sets it.
const char* keptIn(MidiScope scope) {
    switch (scope) {
    case MidiScope::Default: return "As shipped";
    case MidiScope::Rig: return "Rig";
    case MidiScope::Project: return "Project";
    default: return "Scene";
    }
}

const char* typeWord(MidiBindKind kind) {
    switch (kind) {
    case MidiBindKind::ControlChange: return "Control";
    case MidiBindKind::Note:
    case MidiBindKind::NoteEvent: return "Note";
    case MidiBindKind::PitchBend: return "Bend";
    case MidiBindKind::ChannelPressure: return "Pressure";
    case MidiBindKind::Program: return "Program";
    case MidiBindKind::PolyPressure: return "Key pressure";
    case MidiBindKind::Nrpn: return "NRPN";
    case MidiBindKind::Rpn: return "RPN";
    }
    return "Control";
}

struct StatusText {
    std::string text;
    ImU32 colour = 0;
};

StatusText statusFor(const MidiBinding& b, const control::MidiMappingStatus* s, const control::ControlMap& map) {
    const Palette& p = palette();
    if (b.invalid()) {
        return {"Can't be read: " + b.invalidReason, p.error};
    }
    if (s == nullptr) {
        return {"", p.textDisabled};
    }
    const auto byLabel = [&](const std::string& id) {
        const MidiBinding* other = map.findMidi(id);
        return other != nullptr ? fmt::format("{} ({})", control::midiSourceLabel(*other), keptIn(other->scope))
                                : id;
    };
    switch (s->state) {
    case MidiMappingState::Disabled: return {"Off", p.textDisabled};
    case MidiMappingState::DefaultOff: return {"Off", p.textDisabled};
    case MidiMappingState::Overridden:
        // ADR-1705: a rig mapping is replaced (or switched off) in this scene or project, and still applies elsewhere.
        return {b.scope == MidiScope::Rig ? "Replaced here by " + byLabel(s->by) : std::string("Replaced by yours"),
                p.textMuted};
    case MidiMappingState::Shadowed: return {"Hidden by " + byLabel(s->by), p.warning};
    case MidiMappingState::OtherScene: return {"For scene " + b.scene, p.textDisabled};
    case MidiMappingState::Invalid: return {"Can't be read", p.error};
    case MidiMappingState::Active: break;
    }
    if (s->inactiveForScene) {
        // ADR-1705: not a warning -- the rig is for every scene, and this one does not have that destination.
        return {"Not in this scene", p.textDisabled};
    }
    if (s->destinationMissing) {
        return {"Not in this scene", p.warning};
    }
    if (s->device == control::MidiDeviceState::Absent) {
        return {"Device not connected", p.warning};
    }
    if (s->waitingForPickup) {
        return {"Waits to be picked up", p.accent};
    }
    if (s->device == control::MidiDeviceState::ByName) {
        return {"On, found by its name", p.accent};
    }
    return {"On", p.success};
}

// A dot that is lit while something arrived in the last quarter second, and fades over the next.
void activityDot(double now, double last) {
    const float h = ImGui::GetTextLineHeight();
    const float line = ImGui::GetFrameHeight();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const double age = last < 0.0 ? 1e9 : now - last;
    const float glow = age < 0.25 ? 1.0f : (age < 1.0 ? static_cast<float>(1.0 - (age - 0.25) / 0.75) : 0.0f);
    const ImU32 lit = palette().success;
    const ImU32 dim = palette().border;
    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(at.x + h * 0.5f, at.y + line * 0.5f), h * 0.3f,
                                                mixColour(dim, lit, glow));
    ImGui::Dummy(ImVec2(h, line));
}

void tip(const char* text) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_AllowWhenDisabled)) {
        tooltipUnformatted(text);
    }
}

session::Gate off(std::string why) { return session::Gate{session::GateState::Disabled, std::move(why), {}}; }

// The rows of a list with columns: lines between them, and nothing between the columns.
constexpr ImGuiTableFlags kLines = ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_Resizable |
                                   ImGuiTableFlags_NoBordersInBody;

const char* kKindLabels[] = {"Control (CC)", "Note, held or flipped", "Note, as a trigger", "Pitch bend", "Pressure",
                             "Program change", "Key pressure", "NRPN", "RPN"};
const char* kCurveLabels[] = {"Straight", "Fine at the bottom", "Fine at the top",
                              "Fine at both ends"};
const char* kEncoderLabels[] = {"Where it stands", "Steps: two's complement", "Steps: binary offset",
                                "Steps: sign and size"};
const char* kCombineLabels[] = {"The latest wins", "The largest wins", "They add up"};

} // namespace

// ---- the panel -------------------------------------------------------------------------------------------------------

void MidiPanel::learnFor(app::Engine& engine, const std::string& parameterPath) {
    const params::IParameter* p = engine.params().find(parameterPath);
    if (p == nullptr) {
        return;
    }
    learnTarget_ = control::BindingTarget{};
    learnTarget_.parameter = parameterPath;
    learnTarget_.component = p->componentCount() > 1 ? 0 : -1;
    learnTarget_.min = p->softMin(0);
    learnTarget_.max = p->softMax(0);
    engine.control().learn().arm();
    learnMessage_.clear();
}

void MidiPanel::draw(app::Engine& engine) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, 0); // its lists are on the panel itself
    static constexpr kit::Segment kPages[] = {{"Assignments"}, {"Monitor"}, {"Devices"}};
    if (requestedTab_ >= 0) {
        page_ = std::exchange(requestedTab_, -1);
    }
    if (const int pressed = kit::segmented("midi-page", kPages, 3, page_); pressed >= 0) {
        page_ = pressed;
    }
    const float help = kit::metrics().valueAction + 8.0f;
    if (page_ == static_cast<int>(Tab::Assignments)) {
        // The search takes what the two after it leave, on this line, or on one of its own.
        const float after = 140.0f + 8.0f + kit::metrics().fieldHeight + 8.0f + ImGui::CalcTextSize("Show switched off").x + 8.0f;
        ImGui::SameLine(0.0f, 8.0f);
        const bool same = ImGui::GetContentRegionAvail().x - help - after > 180.0f;
        if (!same) {
            helpMark("modulation/midi-mapping");
        }
        kit::searchBox("##midi-search", "Find a control, a device or a value", search_, sizeof(search_),
                       std::max(120.0f, ImGui::GetContentRegionAvail().x - after - (same ? help : 0.0f)));
        ImGui::SameLine(0.0f, 8.0f);
        const char* scopes[] = {"Kept anywhere", "As shipped", "Rig", "Project", "Scene"}; // MidiScope order, after "Kept anywhere"
        ImGui::SetNextItemWidth(kit::comboWidth(scopes));
        kit::combo("##midi-scope", &scopeFilter_, scopes, 5);
        ImGui::SameLine(0.0f, 8.0f);
        kit::check("Show switched off", &showInactive_);
        tip("Those too that do nothing now: switched off, replaced, or for another scene");
        if (same) {
            helpMark("modulation/midi-mapping");
        }
    } else {
        helpMark("modulation/midi-mapping");
    }
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    // On every page: what is heard on the other two can be given to something at once.
    drawLearnBar(engine);
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    switch (page_) {
    case static_cast<int>(Tab::Monitor): drawMonitor(engine); break;
    case static_cast<int>(Tab::Devices): drawDevices(engine); break;
    default: drawAssignments(engine); break;
    }
    ImGui::PopStyleColor();
}

// ---- Learn -----------------------------------------------------------------------------------------------------------

void MidiPanel::drawLearnBar(app::Engine& engine) {
    auto& hub = engine.control();
    auto& learn = hub.learn();
    const Palette& p = palette();
    const auto& devices = hub.midiDevices();
    using State = control::MidiLearn::State;

    if (learn.state() != State::Idle && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
        ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        learn.cancel();
    }
    const bool hasTarget = !learnTarget_.signal.empty() || !learnTarget_.parameter.empty() ||
                           learnTarget_.action != control::MidiAction::None;

    kit::beginCard({.id = "Learn", .folds = false});
    const float edge = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
    // The next part on this line when it fits, else on the next.
    const auto beside = [&](float width) {
        ImGui::SameLine(0.0f, 10.0f);
        if (ImGui::GetCursorPosX() + width > edge) {
            ImGui::NewLine();
        }
    };
    const auto words = [](const char* text) { return kit::metrics().fieldHeight + 8.0f + ImGui::CalcTextSize(text).x; };

    // What it would move, and where it would be kept: always in view.
    ImGui::AlignTextToFramePadding();
    kit::strong("Learn");
    ImGui::SameLine(0.0f, 10.0f);
    pickerForRig_ = learnScope_ == MidiScope::Rig;
    destinationPicker("##learn-destination", engine, learnTarget_, 230.0f);
    pickerForRig_ = false;
    beside(160.0f);
    {
        // Learn only from one device, when the person says so (the filter respects their choice of input).
        std::vector<std::string> labels{"From any device"};
        for (std::size_t i = 0; i < devices.size(); ++i) {
            labels.push_back(slotLabel(devices, i));
        }
        const int current = std::clamp(learn.filterDevice() + 1, 0, static_cast<int>(labels.size()) - 1);
        ImGui::SetNextItemWidth(160.0f);
        if (kit::beginCombo("##learn-from", labels[static_cast<std::size_t>(current)])) {
            for (std::size_t i = 0; i < labels.size(); ++i) {
                if (ImGui::Selectable(fmt::format("{}##from{}", labels[i], i).c_str(), static_cast<int>(i) == current)) {
                    learn.setFilter(static_cast<int>(i) - 1, learn.filterChannel());
                }
            }
            ImGui::EndCombo();
        }
        tip("Which device it listens to while it learns");
    }
    beside(words("Any device"));
    kit::check("Any device", &learnAnyDevice_);
    tip("Every device may then move it. Off: only the one it was learned from.");
    beside(words("Any channel"));
    kit::check("Any channel", &learnAnyChannel_);
    beside(words("Notes trigger"));
    kit::check("Notes trigger", &learnAsTrigger_);
    tip("A note is one short pulse. Off: it is on for as long as the key is held.");
    static constexpr kit::Segment kScopes[] = {
        {.label = "Scene", .tooltip = "Kept with this project, and used in this scene only"},
        {.label = "Project", .tooltip = "Kept with this project, and used in every scene it shows"},
        {.label = "Rig", .tooltip = "For every project, kept on this computer. What a project or a scene says itself comes first."}};
    beside(ImGui::CalcTextSize("Keep in").x + 8.0f + 190.0f);
    ImGui::AlignTextToFramePadding();
    kit::muted("Keep in");
    ImGui::SameLine(0.0f, 8.0f);
    const int scope = learnScope_ == MidiScope::Project ? 1 : (learnScope_ == MidiScope::Rig ? 2 : 0);
    if (const int pressed = kit::segmented("learn-scope", kScopes, 3, scope); pressed >= 0) {
        learnScope_ = pressed == 1 ? MidiScope::Project : pressed == 2 ? MidiScope::Rig : MidiScope::Scene;
    }
    const bool idle = learn.state() == State::Idle;
    const kit::ButtonLook look{.icon = idle ? kit::icon::kMidi : nullptr, .tooltip = idle ? "Listen for the next knob, fader, pad or key. What it moves can be chosen after." : nullptr};
    kit::sameLineRight(kit::buttonSize(idle ? "Learn" : "Cancel", look).x);
    if (kit::button(idle ? "Learn" : "Cancel", look)) {
        if (idle) {
            learn.arm();
            learnMessage_.clear();
        } else {
            learn.cancel();
        }
    }

    if (learn.state() == State::Listening) {
        // Armed: a field of its own colour over the whole row, so it can't be missed.
        const ImVec2 start = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        const float height = kit::metrics().fieldHeight + 6.0f;
        const float pulse = 0.5f + 0.5f * static_cast<float>(std::sin(ImGui::GetTime() * 4.0));
        ImDrawList* draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(start, ImVec2(start.x + width, start.y + height), withAlpha(p.warning, 0.12f + 0.10f * pulse), 4.0f);
        draw->AddRect(start, ImVec2(start.x + width, start.y + height), p.warning, 4.0f);
        kit::markAt(draw, ImVec2(start.x + 18.0f, start.y + height * 0.5f), kit::icon::kMidi, p.warning);
        ImGui::SetCursorScreenPos(ImVec2(start.x + 34.0f, start.y + std::floor((height - ImGui::GetTextLineHeight()) * 0.5f)));
        kit::fitText(hasTarget ? fmt::format("Move a control or play a note for {}", destinationLabel(learnTarget_)) : std::string("Move a control or play a note"));
        ImGui::SetCursorScreenPos(start);
        ImGui::Dummy(ImVec2(width, height));
    } else if (learn.state() == State::Captured) {
        const control::MidiMessage& m = learn.captured();
        MidiBinding candidate =
            control::midiBindingFromMessage(m, devices, learnAnyDevice_, learnAnyChannel_, learnAsTrigger_);
        const auto& map = hub.map();
        const auto collisions = control::midiCollisions(map, hub.sceneKey(), candidate);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(fmt::format("{}, channel {}, {}", m.device < devices.size() ? slotLabel(devices, m.device) : std::string("No device"),
                                           m.channel + 1, control::midiSourceLabel(candidate)).c_str());
        ImGui::SameLine(0.0f, 10.0f);
        ImGui::SetNextItemWidth(170.0f);
        kit::meter(learn.liveValue(), fmt::format("{:.2f}", learn.liveValue()));
        tip(control::midiMessageDescription(m).c_str());
        if (!collisions.empty()) {
            std::string already = "It moves something already: ";
            for (std::size_t i = 0; i < collisions.size(); ++i) {
                already += (i > 0 ? "; " : "") + fmt::format("{} ({})", destinationLabel(collisions[i]->target), keptIn(collisions[i]->scope));
            }
            kit::cardNote(kit::Tone::Warning, already);
        }
        candidate.target = learnTarget_;
        candidate.scope = learnScope_;
        std::string invalid = hasTarget ? "" : "Choose what it moves.";
        if (candidate.kind == MidiBindKind::NoteEvent && learnTarget_.signal.empty() &&
            learnTarget_.action == control::MidiAction::None && hasTarget) {
            invalid = "A trigger is one short pulse: give it a control channel, and let a route turn it into a flash. Or untick Notes trigger.";
            kit::cardNote(kit::Tone::Warning, invalid);
        }
        const session::Gate may = invalid.empty() ? session::Gate::ok() : off(invalid);
        const auto commit = [&](control::MidiLearnCommit how) {
            const std::string id = control::commitMidiLearn(hub.map(), hub.sceneKey(), candidate, how);
            hub.mappingsChanged();
            selected_ = id;
            learn.cancel();
            learnMessage_ = fmt::format("{} moves {} now{}", control::midiSourceLabel(candidate), destinationLabel(learnTarget_),
                                        candidate.scope == MidiScope::Rig ? ", in every scene" : "");
        };
        if (collisions.empty()) {
            if (kit::button("Assign", {.kind = kit::ButtonKind::Primary}, may)) {
                commit(control::MidiLearnCommit::Add);
            }
        } else {
            if (kit::button("Move both", {.kind = kit::ButtonKind::Primary, .tooltip = "What it moves already stays, and it moves this too"}, may)) {
                commit(control::MidiLearnCommit::Add);
            }
            ImGui::SameLine(0.0f, 6.0f);
            if (kit::button("This one only", {.tooltip = "What it moved before is switched off"}, may)) {
                commit(control::MidiLearnCommit::Replace);
            }
        }
        ImGui::SameLine(0.0f, 6.0f);
        if (kit::button("Learn again")) {
            learn.arm();
        }
    } else if (!learnMessage_.empty()) {
        kit::cardNote(kit::Tone::Good, learnMessage_);
    }
    kit::endCard();
}

// ---- the destination picker ------------------------------------------------------------------------------------------

bool MidiPanel::destinationPicker(const char* id, app::Engine& engine, control::BindingTarget& target, float width) {
    bool changed = false;
    const bool none = target.signal.empty() && target.parameter.empty() && target.action == control::MidiAction::None;
    ImGui::SetNextWindowSizeConstraints(ImVec2(380.0f, 240.0f), ImVec2(640.0f, 560.0f));
    ImGui::SetNextItemWidth(width);
    ImGui::PushStyleColor(ImGuiCol_Text, none ? palette().textMuted : palette().text);
    const bool opened = kit::beginCombo(id, none ? std::string("Choose a value") : destinationLabel(target), ImGuiComboFlags_HeightLargest);
    ImGui::PopStyleColor();
    if (!opened && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) && !target.parameter.empty()) {
        if (const params::IParameter* param = engine.params().find(target.parameter)) {
            tooltip("%s: %.3f now, from %.3g to %.3g", param->label().c_str(), static_cast<double>(param->baseComponent(0)),
                    static_cast<double>(param->softMin(0)), static_cast<double>(param->softMax(0)));
        } else {
            tooltip("%s is not in this scene.", target.parameter.c_str());
        }
    }
    if (!opened) {
        return false;
    }
    if (ImGui::IsWindowAppearing()) {
        picker_.open(engine);
    }
    picker_.search("Search values and control channels");
    const std::string_view query = picker_.query();
    const bool searching = !query.empty();
    ImGui::BeginChild("##picker-tree", ImVec2(0.0f, 380.0f));
    ImGui::PushTextWrapPos(0.0f);

    // Control channels first: the modulation path (routes read them), and what the shipped scenes map.
    ImGui::SetNextItemOpen(true, ImGuiCond_Appearing);
    if (ImGui::TreeNodeEx("Control channels", searching ? ImGuiTreeNodeFlags_DefaultOpen : 0)) {
        for (const std::string& channel : engine.controlSource().channels()) {
            const std::string label = "control." + channel;
            if (!containsNoCase(label, query)) {
                continue;
            }
            const bool event = engine.controlSource().isEventChannel(channel);
            if (ImGui::Selectable(fmt::format("{}{}##ch-{}", label, event ? ", a trigger" : "", channel).c_str(),
                                  target.signal == channel && target.parameter.empty())) {
                target = control::BindingTarget{};
                target.signal = channel;
                changed = true;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            ImGui::TextDisabled("%.2f", static_cast<double>(engine.controlSource().value(channel)));
        }
        ImGui::SetNextItemWidth(160.0f);
        ImGui::InputTextWithHint("##new-channel", "New channel", newChannel_, sizeof(newChannel_));
        ImGui::SameLine();
        if (kit::button("Use", {}, newChannel_[0] == '\0' ? off("Give it a name.") : session::Gate::ok())) {
            target = control::BindingTarget{};
            target.signal = newChannel_;
            newChannel_[0] = '\0';
            changed = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::TreePop();
    }

    // ADR-1705: the app actions a press can fire, the keyboard's own commands.
    if (ImGui::TreeNodeEx("App actions", searching ? ImGuiTreeNodeFlags_DefaultOpen : 0)) {
        for (const control::MidiAction a : control::kMidiActions) {
            const std::string label = control::midiActionLabel(a);
            if (!containsNoCase(label, query) && !containsNoCase(control::midiActionName(a), query)) {
                continue;
            }
            if (ImGui::Selectable(fmt::format("{}##act-{}", label, control::midiActionName(a)).c_str(), target.action == a)) {
                target = control::BindingTarget{};
                target.action = a;
                changed = true;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::TreePop();
    }
    if (pickerForRig_) {
        kit::muted("What is marked \"this scene\" does nothing in a scene without it.", true);
    }

    // Then every value a control can move, in the tree Inspect lists them in (ADR-3443).
    const auto note = [this](const std::string& path) {
        return pickerForRig_ && !control::midiRigCommonParameter(path) ? std::string("this scene") : std::string{};
    };
    if (const auto picked = picker_.tree(engine, target.parameter, note)) {
        if (const params::IParameter* param = engine.params().find(*picked)) {
            target = control::BindingTarget{};
            target.parameter = param->path();
            target.component = param->componentCount() > 1 ? 0 : -1;
            target.min = param->softMin(0);
            target.max = param->softMax(0);
            changed = true;
            ImGui::CloseCurrentPopup();
        }
    }
    ImGui::PopTextWrapPos();
    ImGui::EndChild();
    ImGui::EndCombo();
    return changed;
}

// ---- Assignments -----------------------------------------------------------------------------------------------------

void MidiPanel::drawAssignments(app::Engine& engine) {
    auto& hub = engine.control();
    auto& map = hub.map();
    const auto& mapper = hub.mapper();
    const double now = hub.clockSeconds();
    const Palette& p = palette();

    const auto resolved = control::resolveMidiMappings(map, hub.sceneKey());
    int activeCount = 0;
    int inactiveCount = 0;
    for (const auto& r : resolved) {
        (r.state == MidiMappingState::Active ? activeCount : inactiveCount) += 1;
    }

    // Rows, filtered, by stable id.
    struct Row {
        const MidiBinding* b = nullptr;
        MidiMappingState state = MidiMappingState::Active;
        std::string device;
        std::string source;
        std::string destination;
        int sources = 1; // how many active mappings share this source (one source, many destinations)
    };
    std::vector<Row> rows;
    const std::string_view query = search_;
    for (const auto& r : resolved) {
        const MidiBinding& b = *r.binding;
        if (!showInactive_ && r.state != MidiMappingState::Active) {
            continue;
        }
        if (scopeFilter_ > 0 && static_cast<int>(b.scope) != scopeFilter_ - 1) {
            continue;
        }
        Row row{&b, r.state, deviceLabel(b), b.invalid() ? std::string("Can't be read") : control::midiSourceLabel(b),
                destinationLabel(b.target)};
        if (!query.empty() && !containsNoCase(row.device, query) && !containsNoCase(row.source, query) &&
            !containsNoCase(row.destination, query) && !containsNoCase(keptIn(b.scope), query)) {
            continue;
        }
        rows.push_back(std::move(row));
    }
    for (Row& row : rows) {
        if (row.state != MidiMappingState::Active || row.b->invalid()) {
            continue;
        }
        row.sources = static_cast<int>(std::count_if(resolved.begin(), resolved.end(), [&](const auto& r) {
            return r.state == MidiMappingState::Active && control::midiSourcesOverlap(*r.binding, *row.b);
        }));
    }

    // Deferred actions: a row's buttons must not edit the vectors the rows point into mid-loop.
    enum class Action { None, Toggle, Duplicate, Remove, Restore, Promote, ToRig, RigToScene, RigOverride };
    Action action = Action::None;
    std::string actionId;

    // Wide (the bottom dock): the editor sits beside the table, which keeps its height. Narrow: below it.
    const float foot = kit::metrics().fieldHeight + 8.0f;
    const bool sideBySide = !selected_.empty() && ImGui::GetContentRegionAvail().x > 1100.0f;
    const float editorHeight =
        selected_.empty() || sideBySide ? 0.0f : std::min(340.0f, ImGui::GetContentRegionAvail().y * 0.55f);
    if (sideBySide) {
        ImGui::BeginChild("##midi-table-side", ImVec2(ImGui::GetContentRegionAvail().x * 0.6f, 0.0f));
    }
    // Where there is little room the kind goes, which the control says too, and what it moves and its range share the rest.
    const bool tight = ImGui::GetContentRegionAvail().x < 900.0f;
    if (rows.empty()) {
        ImGui::BeginChild("##midi-none", ImVec2(0.0f, -editorHeight - foot));
        kit::muted(map.midi.empty() && map.midiUser.empty() && map.midiRig.empty() ? "Nothing is assigned yet" : "Nothing like it");
        ImGui::EndChild();
    } else if (ImGui::BeginTable("##midi-assignments", 11, kLines | ImGuiTableFlags_Sortable | ImGuiTableFlags_Hideable, ImVec2(0.0f, -editorHeight - foot))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("On", ImGuiTableColumnFlags_NoSort | ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("Device");
        ImGui::TableSetupColumn("Channel");
        ImGui::TableSetupColumn("Type", tight ? ImGuiTableColumnFlags_Disabled : ImGuiTableColumnFlags_None);
        ImGui::TableSetupColumn("Control", ImGuiTableColumnFlags_DefaultSort);
        ImGui::TableSetupColumn("Moves", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Range", ImGuiTableColumnFlags_NoSort | (tight ? ImGuiTableColumnFlags_WidthStretch : ImGuiTableColumnFlags_None));
        ImGui::TableSetupColumn("Kept in");
        ImGui::TableSetupColumn("State");
        ImGui::TableSetupColumn("Now", ImGuiTableColumnFlags_NoSort);
        ImGui::TableSetupColumn("##do", ImGuiTableColumnFlags_NoSort | ImGuiTableColumnFlags_WidthFixed, kit::metrics().valueAction * 2.0f + 4.0f);
        kit::headersRow();
        if (ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs(); specs != nullptr && specs->SpecsCount > 0) {
            const ImGuiTableColumnSortSpecs& s = specs->Specs[0];
            const bool asc = s.SortDirection == ImGuiSortDirection_Ascending;
            std::stable_sort(rows.begin(), rows.end(), [&](const Row& a, const Row& b) {
                const auto cmp = [&](const auto& x, const auto& y) { return asc ? x < y : y < x; };
                switch (s.ColumnIndex) {
                case 1: return cmp(a.device, b.device);
                case 2: return cmp(a.b->channel, b.b->channel);
                case 3: return cmp(static_cast<int>(a.b->kind), static_cast<int>(b.b->kind));
                case 4: return cmp(std::make_pair(static_cast<int>(a.b->kind), a.b->number),
                                   std::make_pair(static_cast<int>(b.b->kind), b.b->number));
                case 5: return cmp(a.destination, b.destination);
                case 7: return cmp(static_cast<int>(a.b->scope), static_cast<int>(b.b->scope));
                case 8: return cmp(static_cast<int>(a.state), static_cast<int>(b.state));
                default: return false;
                }
            });
        }
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(rows.size()));
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                const Row& row = rows[static_cast<std::size_t>(i)];
                const MidiBinding& b = *row.b;
                const control::MidiMappingStatus* status = mapper.status(b.id);
                ImGui::PushID(b.id.c_str());
                ImGui::TableNextRow();
                const bool inactive = row.state != MidiMappingState::Active;
                ImGui::TableNextColumn();
                bool on = control::midiMappingEnabled(map, b.id);
                ImGui::BeginDisabled(b.invalid());
                if (kit::check("##on", &on)) {
                    action = Action::Toggle;
                    actionId = b.id;
                }
                ImGui::EndDisabled();
                ImGui::TableNextColumn();
                const bool selected = selected_ == b.id;
                if (inactive) {
                    ImGui::PushStyleColor(ImGuiCol_Text, colour(p.textDisabled));
                }
                ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.0f, 0.5f));
                ImGui::GetCurrentWindow()->DC.CurrLineTextBaseOffset = 0.0f; // it is as tall as the box before it, and starts where it does
                if (ImGui::Selectable(row.device.c_str(), selected,
                                      ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap, ImVec2(0.0f, kit::metrics().fieldHeight))) {
                    selected_ = b.id;
                }
                ImGui::PopStyleVar();
                if (const kit::MenuLook look; ImGui::BeginPopupContextItem("##row-menu")) {
                    selected_ = b.id;
                    if (ImGui::MenuItem(on ? "Switch off" : "Switch on", nullptr, false, !b.invalid())) {
                        action = Action::Toggle;
                        actionId = b.id;
                    }
                    if (ImGui::MenuItem("Duplicate", nullptr, false, !b.invalid())) {
                        action = Action::Duplicate;
                        actionId = b.id;
                    }
                    // ADR-1705: between the rig and this project.
                    if (b.scope != MidiScope::Rig) {
                        if (ImGui::MenuItem(b.scope == MidiScope::Default ? "Copy to the rig" : "Move to the rig", nullptr,
                                            false, !b.invalid())) {
                            action = Action::ToRig;
                            actionId = b.id;
                        }
                        if (ImGui::IsItemHovered()) {
                            tooltip("For every project, kept on this computer. What a project or a scene says itself comes first.");
                        }
                    } else {
                        if (ImGui::MenuItem("Move into this scene", nullptr, false, !b.invalid())) {
                            action = Action::RigToScene;
                            actionId = b.id;
                        }
                        if (ImGui::IsItemHovered()) {
                            tooltip("Out of the rig, so other projects lose it, and into this project, for scene %s.", hub.sceneKey().c_str());
                        }
                        if (ImGui::MenuItem("Change it in this scene only", nullptr, false, !b.invalid())) {
                            action = Action::RigOverride;
                            actionId = b.id;
                        }
                        if (ImGui::IsItemHovered()) {
                            tooltip("The rig keeps it, and this scene gets a copy of its own.");
                        }
                    }
                    if (b.scope == MidiScope::Default) {
                        if (ImGui::MenuItem("Back to as shipped")) {
                            action = Action::Restore;
                            actionId = b.id;
                        }
                    } else if (b.scope == MidiScope::Rig) {
                        if (ImGui::MenuItem("Remove from the rig")) {
                            action = Action::Remove;
                            actionId = b.id;
                        }
                        if (ImGui::IsItemHovered()) {
                            tooltip("It is gone in every project.");
                        }
                    } else {
                        if (!b.overrides.empty() && ImGui::MenuItem("Back to as shipped")) {
                            action = Action::Restore;
                            actionId = b.overrides;
                        }
                        if (ImGui::MenuItem("Ship it with the scene", nullptr, false, !b.invalid())) {
                            action = Action::Promote;
                            actionId = b.id;
                        }
                        if (ImGui::IsItemHovered()) {
                            tooltip("Whoever opens the scene gets it. It is written when the project is saved.");
                        }
                        if (ImGui::MenuItem("Remove")) {
                            action = Action::Remove;
                            actionId = b.id;
                        }
                    }
                    ImGui::EndPopup();
                }
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(channelLabel(b.channel).c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(typeWord(b.kind));
                ImGui::TableNextColumn();
                kit::monoText(row.source, inactive ? p.textDisabled : 0);
                if (row.sources > 1) {
                    ImGui::SameLine();
                    ImGui::TextColored(colour(p.accent), "+%d", row.sources - 1);
                    if (ImGui::IsItemHovered()) {
                        tooltip("It moves %d things.", row.sources);
                    }
                }
                ImGui::TableNextColumn();
                kit::fitText(row.destination, inactive ? p.textDisabled : p.text);
                ImGui::TableNextColumn();
                if (!b.invalid()) {
                    kit::fitText(behaviourLabel(b), inactive ? p.textDisabled : p.text);
                }
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(keptIn(b.scope));
                if (inactive) {
                    ImGui::PopStyleColor();
                }
                ImGui::TableNextColumn();
                const StatusText st = statusFor(b, status, map);
                ImGui::TextColored(colour(st.colour), "%s", st.text.c_str());
                ImGui::TableNextColumn();
                activityDot(now, status != nullptr ? status->lastSeconds : -1.0);
                ImGui::SameLine(0.0f, 4.0f);
                ImGui::SetNextItemWidth(tight ? 40.0f : 64.0f);
                kit::meter(status != nullptr ? std::max(status->lastInput, 0.0f) : 0.0f);
                ImGui::TableNextColumn();
                if (kit::iconButton("Change", kit::icon::kEdit, "Change it")) {
                    selected_ = b.id;
                }
                ImGui::SameLine(0.0f, 4.0f);
                if (kit::iconButton("Remove", kit::icon::kTrash, b.scope == MidiScope::Rig ? "Remove it from the rig: it is gone in every project" : "Remove it",
                                    b.scope == MidiScope::Default ? off("It comes with the scene. Switch it off instead.") : session::Gate::ok())) {
                    action = Action::Remove;
                    actionId = b.id;
                }
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }

    switch (action) {
    case Action::Toggle: control::setMidiMappingEnabled(map, actionId, !control::midiMappingEnabled(map, actionId)); break;
    case Action::Duplicate: selected_ = control::duplicateMidiMapping(map, hub.sceneKey(), actionId); break;
    case Action::Remove:
        control::removeMidiMapping(map, actionId);
        if (selected_ == actionId) selected_.clear();
        break;
    case Action::Restore: control::restoreMidiDefault(map, actionId); selected_ = actionId; break;
    case Action::Promote: control::promoteMidiMappingToDefault(map, actionId); break;
    case Action::ToRig: selected_ = control::promoteMidiMappingToRig(map, actionId); break;
    case Action::RigToScene: control::demoteMidiRigMappingToScene(map, hub.sceneKey(), actionId); break;
    case Action::RigOverride: selected_ = control::overrideMidiRigMappingInScene(map, hub.sceneKey(), actionId); break;
    case Action::None: break;
    }
    if (action != Action::None) {
        hub.mappingsChanged();
    }
    ImGui::AlignTextToFramePadding();
    kit::muted(fmt::format("{} on, {} off", activeCount, inactiveCount));
    tip(("Scene " + hub.sceneKey()).c_str());
    kit::sameLineRight(kit::buttonSize("Reset the scene's...").x);
    if (kit::button("Reset the scene's...", {.tooltip = "Take out what this scene says itself"})) {
        ImGui::OpenPopup("Reset what this scene assigns?");
    }
    // ADR-2663: the kit's dialog: padding, Cancel then Reset on the right, Return and Escape.
    if (kit::beginDialog(nullptr, "", "Reset what this scene assigns?", false, 440.0f)) {
        ImGui::TextWrapped("What this scene assigns itself is removed, and everything it came with is on again. The project's and the "
                           "rig's stay. Close the project without saving to get them back.");
        const kit::DialogButton buttons[] = {
            {"Cancel", kit::ButtonRole::Cancel, session::Gate::ok()},
            {"Reset", kit::ButtonRole::Destructive, session::Gate::ok()},
        };
        const int pressed = kit::dialogFooter(buttons);
        if (pressed == 1) {
            control::resetSceneMidiMappings(map, hub.sceneKey());
            hub.mappingsChanged();
        }
        kit::endDialog(nullptr, "", pressed >= 0);
    }
    if (sideBySide) {
        ImGui::EndChild();
        ImGui::SameLine(0.0f, 12.0f);
    }
    if (!selected_.empty()) {
        drawEditor(engine);
    }
}

// ---- the editor ------------------------------------------------------------------------------------------------------

void MidiPanel::drawEditor(app::Engine& engine) {
    auto& hub = engine.control();
    auto& map = hub.map();
    const MidiBinding* shown = map.findMidi(selected_);
    if (shown == nullptr) {
        selected_.clear();
        return;
    }
    ImGui::BeginChild("##midi-editor", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
    const control::MidiMappingStatus* status = hub.mapper().status(shown->id);
    kit::Heading heading{.text = keptIn(shown->scope)};
    if (shown->scope == MidiScope::Default) {
        heading.tooltip = "It comes with the scene. A change is kept as the scene's own, and this one stays as it is.";
    } else if (shown->scope == MidiScope::Rig) {
        heading.tooltip = "For every project, kept on this computer. A change here changes it everywhere.";
    }
    const std::string title = fmt::format("{} to {}", control::midiSourceLabel(*shown), destinationLabel(shown->target));
    if (!kit::beginCard({.id = "Assignment", .title = title, .state = heading, .folds = false})) {
        kit::endCard();
        ImGui::EndChild();
        return;
    }
    if (shown->invalid()) {
        kit::cardNote(kit::Tone::Bad, "It was saved in a way that can't be read: " + shown->invalidReason);
        if (kit::button("Remove")) {
            control::removeMidiMapping(map, shown->id);
            hub.mappingsChanged();
            selected_.clear();
        }
        kit::endCard();
        ImGui::EndChild();
        return;
    }
    if (status != nullptr && status->lastSeconds >= 0.0) {
        kit::textRow("Last", fmt::format("{:.3f} gave {:.4g}, {:.1f} s ago{}", status->lastInput, status->lastOutput, hub.clockSeconds() - status->lastSeconds,
                                         status->held > 0 ? fmt::format(", {} held", status->held) : ""), kit::Tone::Muted);
    } else {
        kit::textRow("Last", "Nothing came in", kit::Tone::Muted);
    }

    // Every edit goes through editableMidiMapping: a user mapping is edited in place, a default gets its overriding copy.
    MidiBinding edit = *shown;
    bool changed = false;
    const auto& devices = hub.midiDevices();
    const float shares[] = {1.0f, 1.0f};
    const bool two = ImGui::GetContentRegionAvail().x > 620.0f;
    if (kit::beginColumns("##midi-edit-cols", std::span(shares, two ? 2u : 1u))) {
        // Device.
        {
            std::string preview = deviceLabel(edit);
            if (status != nullptr && status->device == control::MidiDeviceState::Absent) {
                preview += ", not connected";
            }
            (void)kit::fieldRow("Device");
            if (kit::beginCombo("##Device", preview)) {
                if (ImGui::Selectable("Any device", edit.device.empty() && (edit.source == "*" || edit.source.empty()))) {
                    edit.device.clear();
                    edit.deviceName.clear();
                    edit.source = "*";
                    changed = true;
                }
                for (std::size_t i = 0; i < devices.size(); ++i) {
                    const std::string label =
                        slotLabel(devices, i) + (devices[i].connected ? "" : ", not connected") + "##dev" + std::to_string(i);
                    if (ImGui::Selectable(label.c_str(), edit.device == devices[i].id)) {
                        edit.device = devices[i].id;
                        edit.deviceName = devices[i].name;
                        edit.source = "*";
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            }
            kit::rowTip("On another computer it is found by its name. Any device: two that send the same both move it.");
        }
        // Channel.
        {
            int channel = edit.channel + 1;
            const char* channels[] = {"Any", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12", "13", "14",
                                      "15", "16"};
            (void)kit::fieldRow("Channel", 90.0f);
            if (kit::combo("##Channel", &channel, channels, 17)) {
                edit.channel = channel - 1;
                changed = true;
            }
        }
        // Type and number.
        int kind = static_cast<int>(edit.kind);
        (void)kit::fieldRow("Type");
        if (kit::combo("##Type", &kind, kKindLabels, IM_ARRAYSIZE(kKindLabels))) {
            edit.kind = static_cast<MidiBindKind>(kind);
            changed = true;
        }
        if (control::midiBindKindHasNumber(edit.kind)) {
            const bool wide = edit.kind == MidiBindKind::Nrpn || edit.kind == MidiBindKind::Rpn;
            int number = edit.number;
            const bool note = control::midiBindKindIsNote(edit.kind) || edit.kind == MidiBindKind::PolyPressure;
            const auto beside = [](const std::string& text) {
                ImGui::SameLine(0.0f, 8.0f);
                ImGui::AlignTextToFramePadding();
                kit::muted(text);
            };
            (void)kit::fieldRow(wide ? "Parameter" : note ? "Note" : "Number", 90.0f);
            if (ImGui::InputInt("##number", &number, 0)) {
                edit.number = std::clamp(number, -1, wide ? 16383 : 127);
                changed = true;
            }
            kit::rowTip("-1 is any");
            if (note) {
                beside(edit.number < 0 ? "Any" : control::midiNoteName(edit.number));
                int high = edit.numberHigh;
                (void)kit::fieldRow("Up to", 90.0f);
                if (ImGui::InputInt("##to note", &high, 0)) {
                    edit.numberHigh = std::clamp(high, -1, 127);
                    changed = true;
                }
                kit::rowTip("-1 is that one note only");
                beside(edit.numberHigh < 0 ? "One note" : control::midiNoteName(edit.numberHigh));
            } else if (edit.number < 0) {
                beside("Any");
            }
        }
        if (edit.kind == MidiBindKind::ControlChange) {
            int encoder = static_cast<int>(edit.encoder);
            (void)kit::fieldRow("It sends");
            if (kit::combo("##Encoder", &encoder, kEncoderLabels, IM_ARRAYSIZE(kEncoderLabels))) {
                edit.encoder = static_cast<control::MidiEncoder>(encoder);
                changed = true;
            }
            kit::rowTip("Knobs and faders send where they stand. An endless knob sends steps, in one of three ways: its manual says which.");
        }

        kit::nextColumn();
        (void)kit::fieldRow("Moves");
        pickerForRig_ = shown->scope == MidiScope::Rig;
        if (destinationPicker("##edit-destination", engine, edit.target, -1.0f)) {
            changed = true;
        }
        pickerForRig_ = false;
        if (status != nullptr && status->inactiveForScene) {
            kit::cardNote(kit::Tone::Muted, "This scene does not have it, so nothing moves here.");
        } else if (status != nullptr && status->destinationMissing) {
            kit::cardNote(kit::Tone::Warning, "This scene does not have it. It works again in one that does.");
        }
        if (!edit.target.parameter.empty()) {
            if (const params::IParameter* param = engine.params().find(edit.target.parameter);
                param != nullptr && param->componentCount() > 1) {
                int component = edit.target.component;
                (void)kit::fieldRow("Part", 90.0f);
                if (ImGui::InputInt("##Component", &component, 0)) {
                    edit.target.component = std::clamp(component, -1, static_cast<int>(param->componentCount()) - 1);
                    changed = true;
                }
                kit::rowTip("Which of its numbers, from 0. -1 is all of them.");
            }
        }
        const bool note = control::midiBindKindIsNote(edit.kind);
        const bool isAction = edit.target.action != control::MidiAction::None; // ADR-1705
        if (isAction) {
            kit::textRow("Happens", "Once with every press", kit::Tone::Muted);
            kit::rowTip("When a note starts, a program changes, or the control passes half-way up");
        }
        if (note && !isAction) {
            int behaviour = edit.kind == MidiBindKind::NoteEvent ? 2 : (edit.toggle ? 1 : 0);
            const char* behaviours[] = {"On while held", "Each press flips it", "One short pulse"};
            (void)kit::fieldRow("A press");
            if (kit::combo("##Behaviour", &behaviour, behaviours, 3)) {
                edit.kind = behaviour == 2 ? MidiBindKind::NoteEvent : MidiBindKind::Note;
                edit.toggle = behaviour == 1;
                changed = true;
            }
            if (!(edit.kind == MidiBindKind::Note && edit.toggle)) {
                changed |= kit::checkRow("By how hard", &edit.velocity, "How hard the key is played sets the level");
            }
            if (edit.kind == MidiBindKind::NoteEvent && edit.target.signal.empty()) {
                kit::cardNote(kit::Tone::Warning, "A pulse sets a value and leaves it there. For a flash, move a control channel and let a route shape it.");
            }
        }
        float range[2] = {edit.target.min, edit.target.max};
        if (!isAction) {
            (void)kit::fieldRow(note ? "Off and on" : "From, to");
            if (kit::numbers("##range", range, 2, -1.0e6f, 1.0e6f, "%.3g", 0.01f)) {
                edit.target.min = range[0];
                edit.target.max = range[1];
                changed = true;
            }
        }
        changed |= kit::checkRow("Turned round", &edit.invert, "Up is down");
        const bool relative = edit.kind == MidiBindKind::ControlChange && edit.encoder != control::MidiEncoder::Absolute;
        if (!relative && edit.kind != MidiBindKind::Program) {
            int curve = static_cast<int>(edit.curve);
            (void)kit::fieldRow("Curve");
            if (kit::combo("##Curve", &curve, kCurveLabels, IM_ARRAYSIZE(kCurveLabels))) {
                edit.curve = static_cast<control::MidiCurve>(curve);
                changed = true;
            }
        }
        changed |= kit::sliderRow(relative ? "Step" : "Times", &edit.scale, 0.0f, 4.0f, "%.2f");
        if (!relative) {
            changed |= kit::sliderRow("Plus", &edit.offset, -1.0f, 1.0f, "%.2f");
        }
        if (control::midiBindKindIsContinuous(edit.kind)) {
            changed |= kit::sliderRow("Smooth", &edit.smoothMs, 0.0f, 1000.0f, "%.0f ms");
            if (!relative) {
                changed |= kit::checkRow("Pick up", &edit.pickup, "It waits until the knob is where the value is, so the first touch does not jump");
            }
        }
        // Combination: a property of the destination, shared by every mapping on it.
        const auto keys = control::midiDestinationKeys(edit.target);
        if (!keys.empty()) {
            const std::string& key = keys.back();
            int drivers = 0;
            for (const auto& r : control::resolveMidiMappings(map, hub.sceneKey())) {
                if (r.state != MidiMappingState::Active) continue;
                const auto other = control::midiDestinationKeys(r.binding->target);
                drivers += std::find(other.begin(), other.end(), key) != other.end() ? 1 : 0;
            }
            int policy = static_cast<int>(map.combineFor(key));
            ImGui::BeginDisabled(note && edit.kind == MidiBindKind::NoteEvent);
            (void)kit::fieldRow("With others");
            if (kit::combo("##Combine", &policy, kCombineLabels, IM_ARRAYSIZE(kCombineLabels))) {
                map.setCombine(key, static_cast<control::MidiCombine>(policy));
                hub.mappingsChanged();
            }
            ImGui::EndDisabled();
            kit::rowTip(fmt::format("{} move {}. This holds for all of them.", drivers, key).c_str());
        }
        kit::endColumns();
    }

    // What can be done with it.
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    const bool enabled = control::midiMappingEnabled(map, shown->id);
    if (kit::button(enabled ? "Switch off" : "Switch on")) {
        control::setMidiMappingEnabled(map, shown->id, !enabled);
        hub.mappingsChanged();
    }
    ImGui::SameLine();
    if (kit::button("Duplicate")) {
        selected_ = control::duplicateMidiMapping(map, hub.sceneKey(), shown->id);
        hub.mappingsChanged();
        changed = false;
    }
    ImGui::SameLine();
    if (shown->scope == MidiScope::Default) {
        const bool asShipped = enabled && (status == nullptr || status->state != MidiMappingState::Overridden);
        if (kit::button("Back to as shipped", {}, asShipped ? off("It is.") : session::Gate::ok())) {
            control::restoreMidiDefault(map, shown->id);
            hub.mappingsChanged();
        }
    } else {
        if (!shown->overrides.empty()) {
            if (kit::button("Back to as shipped")) {
                const std::string def = shown->overrides;
                control::restoreMidiDefault(map, def);
                selected_ = def;
                hub.mappingsChanged();
                changed = false;
            }
            ImGui::SameLine();
        }
        if (kit::button("Remove")) {
            control::removeMidiMapping(map, shown->id);
            selected_.clear();
            hub.mappingsChanged();
            changed = false;
        }
        ImGui::SameLine();
        const int was = shown->scope == MidiScope::Project ? 1 : (shown->scope == MidiScope::Rig ? 2 : 0);
        int scope = was;
        const char* scopes[] = {"Scene", "Project", "Rig"};
        ImGui::AlignTextToFramePadding();
        kit::muted("Keep in");
        ImGui::SameLine(0.0f, 8.0f);
        ImGui::SetNextItemWidth(kit::comboWidth(scopes));
        if (kit::combo("##Scope", &scope, scopes, 3) && scope != was) {
            const std::string id = shown->id;
            if (scope == 2) {
                // ADR-1705: into the rig, out of the project.
                selected_ = control::promoteMidiMappingToRig(map, id);
                hub.mappingsChanged();
                changed = false;
            } else if (was == 2) {
                // Out of the rig into this project (this scene, or the whole project).
                if (control::demoteMidiRigMappingToScene(map, hub.sceneKey(), id) && scope == 1) {
                    if (MidiBinding* moved = map.findMidi(id)) {
                        moved->scope = MidiScope::Project;
                        moved->scene.clear();
                    }
                }
                hub.mappingsChanged();
                changed = false;
            } else {
                edit.scope = scope == 1 ? MidiScope::Project : MidiScope::Scene;
                edit.scene = scope == 1 ? std::string() : hub.sceneKey();
                changed = true;
            }
        }
        tip("Scene: this scene of this project. Project: every scene of it. Rig: every project, kept on this computer.");
    }
    if (changed && !selected_.empty()) {
        if (MidiBinding* target = control::editableMidiMapping(map, hub.sceneKey(), selected_)) {
            // The edit lands on the user mapping; its identity and layer stay its own.
            const std::string id = target->id;
            const MidiScope scope = shown->scope == MidiScope::Default ? target->scope : edit.scope;
            const std::string scene = shown->scope == MidiScope::Default ? target->scene : edit.scene;
            const std::string overrides = target->overrides;
            *target = edit;
            target->id = id;
            target->idAuthored = false;
            target->scope = scope;
            target->scene = scene;
            target->overrides = overrides;
            selected_ = id;
            hub.mappingsChanged();
        }
    }
    kit::endCard();
    ImGui::EndChild();
}

// ---- Monitor ---------------------------------------------------------------------------------------------------------

void MidiPanel::drawMonitor(app::Engine& engine) {
    auto& hub = engine.control();
    auto& monitor = hub.monitor();
    const auto& devices = hub.midiDevices();
    const double now = hub.clockSeconds();
    const Palette& p = palette();

    if (kit::button(paused_ ? "Go on###pause" : "Pause###pause", {.icon = paused_ ? kit::icon::kPlay : kit::icon::kPause})) {
        paused_ = !paused_;
        frozen_.clear();
        if (paused_) {
            for (std::size_t i = 0; i < monitor.size(); ++i) {
                frozen_.push_back(monitor.row(i));
            }
        }
    }
    ImGui::SameLine();
    if (kit::button("Clear")) {
        monitor.clear();
        frozen_.clear();
        monitorSelected_ = -1;
    }
    ImGui::SameLine();
    {
        std::vector<std::string> labels{"Every device"};
        for (std::size_t i = 0; i < devices.size(); ++i) {
            labels.push_back(slotLabel(devices, i));
        }
        int current = std::clamp(monitorDevice_ + 1, 0, static_cast<int>(labels.size()) - 1);
        ImGui::SetNextItemWidth(160.0f);
        if (kit::beginCombo("##mon-device", labels[static_cast<std::size_t>(current)].c_str())) {
            for (std::size_t i = 0; i < labels.size(); ++i) {
                if (ImGui::Selectable(labels[i].c_str(), static_cast<int>(i) == current)) {
                    monitorDevice_ = static_cast<int>(i) - 1;
                }
            }
            ImGui::EndCombo();
        }
    }
    ImGui::SameLine();
    {
        int channel = monitorChannel_ + 1;
        const char* channels[] = {"Every channel", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12", "13", "14",
                                  "15", "16"};
        ImGui::SetNextItemWidth(kit::comboWidth({"Every channel"}));
        if (kit::combo("##mon-channel", &channel, channels, 17)) {
            monitorChannel_ = channel - 1;
        }
    }
    ImGui::SameLine();
    const char* kinds[] = {"Every kind", "Notes", "Controls", "Bend and pressure", "NRPN and RPN", "Programs and the rest"};
    ImGui::SetNextItemWidth(kit::comboWidth(kinds));
    kit::combo("##mon-kind", &monitorKind_, kinds, 6);
    ImGui::SameLine();
    bool coalesce = monitor.coalesce();
    if (kit::check("One line for a knob", &coalesce)) {
        monitor.setCoalesce(coalesce);
    }
    if (ImGui::IsItemHovered()) {
        tooltip("A turning knob is one line that changes, not one for every value");
    }
    ImGui::SameLine();
    bool clock = monitor.showClock();
    if (kit::check("Clock too", &clock)) {
        monitor.setShowClock(clock);
    }
    ImGui::SameLine();
    double newest = -1.0;
    for (const auto& a : hub.deviceActivity()) {
        newest = std::max(newest, a.lastSeconds);
    }
    activityDot(now, newest);
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    kit::muted(newest >= 0.0 && now - newest < 1.0 ? "Receiving" : "Quiet");

    const auto passes = [&](const control::MidiMonitor::Row& row) {
        const control::MidiMessage& m = row.message;
        if (monitorDevice_ >= 0 && m.device != monitorDevice_) return false;
        const bool hasChannel = m.continuous() || m.kind == control::MidiKind::NoteOn ||
                                m.kind == control::MidiKind::NoteOff || m.kind == control::MidiKind::ProgramChange;
        if (monitorChannel_ >= 0 && (!hasChannel || m.channel != monitorChannel_)) return false;
        using K = control::MidiKind;
        switch (monitorKind_) {
        case 1: return m.kind == K::NoteOn || m.kind == K::NoteOff;
        case 2: return m.kind == K::ControlChange;
        case 3: return m.kind == K::PitchBend || m.kind == K::ChannelPressure || m.kind == K::PolyPressure;
        case 4: return m.kind == K::Nrpn || m.kind == K::Rpn || (m.flags & control::kMidiNrpnPart) != 0;
        case 5: return !m.continuous() && m.kind != K::NoteOn && m.kind != K::NoteOff;
        default: return true;
        }
    };
    std::vector<control::MidiMonitor::Row> rows;
    if (paused_) {
        for (const auto& r : frozen_) {
            if (passes(r)) rows.push_back(r);
        }
    } else {
        rows.reserve(monitor.size());
        for (std::size_t i = 0; i < monitor.size(); ++i) {
            if (passes(monitor.row(i))) rows.push_back(monitor.row(i));
        }
    }

    const float footer = ImGui::GetFrameHeightWithSpacing() * 1.2f;
    if (ImGui::BeginTable("##midi-monitor", 9, kLines, ImVec2(0.0f, -footer))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Time");
        ImGui::TableSetupColumn("Device");
        ImGui::TableSetupColumn("Channel");
        ImGui::TableSetupColumn("Type");
        ImGui::TableSetupColumn("Number");
        ImGui::TableSetupColumn("Sent");
        ImGui::TableSetupColumn("Value");
        ImGui::TableSetupColumn("Meaning", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Moves");
        kit::headersRow();
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(rows.size()));
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                // Newest first.
                const auto& row = rows[rows.size() - 1 - static_cast<std::size_t>(i)];
                const control::MidiMessage& m = row.message;
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::PushID(i);
                const bool part = (m.flags & control::kMidiNrpnPart) != 0;
                if (row.ignored || part) {
                    ImGui::PushStyleColor(ImGuiCol_Text, colour(p.textDisabled));
                }
                if (ImGui::Selectable(fmt::format("{:8.3f}", row.seconds).c_str(), monitorSelected_ == i,
                                      ImGuiSelectableFlags_SpanAllColumns)) {
                    monitorSelected_ = i;
                }
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(m.device < devices.size() ? slotLabel(devices, m.device).c_str() : "-");
                ImGui::TableNextColumn();
                if (m.continuous() || m.kind == control::MidiKind::NoteOn || m.kind == control::MidiKind::NoteOff ||
                    m.kind == control::MidiKind::ProgramChange) {
                    ImGui::Text("%d", m.channel + 1);
                }
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(control::midiKindName(m.kind));
                ImGui::TableNextColumn();
                switch (m.kind) {
                case control::MidiKind::Nrpn:
                case control::MidiKind::Rpn: ImGui::Text("%u", m.param); break;
                case control::MidiKind::NoteOn:
                case control::MidiKind::NoteOff:
                case control::MidiKind::PolyPressure:
                    ImGui::Text("%u %s", m.data1, control::midiNoteName(m.data1).c_str());
                    break;
                case control::MidiKind::ControlChange:
                case control::MidiKind::ProgramChange: ImGui::Text("%u", m.data1); break;
                default: break;
                }
                ImGui::TableNextColumn();
                if (m.kind == control::MidiKind::PitchBend || m.kind == control::MidiKind::Nrpn || m.kind == control::MidiKind::Rpn) {
                    ImGui::Text("%u", m.value14);
                } else if (m.continuous() || m.kind == control::MidiKind::NoteOn) {
                    ImGui::Text("%u", m.data2);
                }
                ImGui::TableNextColumn();
                if (m.continuous() || m.kind == control::MidiKind::NoteOn) {
                    ImGui::Text("%.3f", static_cast<double>(m.normalized()));
                }
                ImGui::TableNextColumn();
                std::string meaning = control::midiMessageDescription(m);
                if (row.repeats > 1) meaning += fmt::format(", {} times", row.repeats);
                if (part) meaning += ", part of an NRPN or RPN";
                if (row.ignored) meaning += ", its device is switched off";
                ImGui::TextUnformatted(meaning.c_str());
                ImGui::TableNextColumn();
                if (row.matched > 0) {
                    ImGui::TextColored(colour(p.success), "%u", row.matched);
                }
                if (row.ignored || part) {
                    ImGui::PopStyleColor();
                }
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
    // The reverse workflow: a message seen here becomes the source to assign.
    const bool haveRow = monitorSelected_ >= 0 && monitorSelected_ < static_cast<int>(rows.size());
    const bool can = haveRow && control::MidiLearn::learnable(rows[rows.size() - 1 - static_cast<std::size_t>(monitorSelected_)].message);
    if (kit::button("Learn from this one", {.tooltip = "As if it had just been moved: then choose what it moves"},
                    can ? session::Gate::ok() : off(haveRow ? "Nothing can be moved by it." : "Choose a line first."))) {
        hub.learn().captureFrom(rows[rows.size() - 1 - static_cast<std::size_t>(monitorSelected_)].message);
    }
    ImGui::SameLine(0.0f, 10.0f);
    ImGui::AlignTextToFramePadding();
    kit::muted(fmt::format("{} of {}", rows.size(), monitor.size()));
    tip(fmt::format("The last {} are kept", control::MidiMonitor::kCapacity).c_str());
}

// ---- Devices ---------------------------------------------------------------------------------------------------------

void MidiPanel::drawDevices(app::Engine& engine) {
    allInputsButton_ = {};
    auto& hub = engine.control();
    auto& map = hub.map();
    const auto status = hub.status();
    const auto& devices = hub.midiDevices();
    const auto& activity = hub.deviceActivity();
    const double now = hub.clockSeconds();
    const Palette& p = palette();

    if (!control::hasMidiBackend()) {
        kit::muted("This computer has no MIDI");
        return;
    }
    const bool every = map.midiFilter.empty() || map.midiFilter == "*";
    const bool twoCards = ImGui::GetContentRegionAvail().x > 760.0f;
    const float shares[] = {1.0f, 1.0f};
    if (kit::beginColumns("##midi-device-cards", std::span(shares, twoCards ? 2u : 1u))) {
        kit::Heading state{.text = fmt::format("{} connected", status.midiSources.size()), .dot = 1};
        if (!status.midiOpen) {
            state = {.text = "Closed", .tone = kit::Tone::Warning};
        }
        if (kit::beginCard({.id = "Input", .title = "Input", .state = state})) {
            if (status.midiOpen) {
                kit::textRow("Listening to", every || status.midiChosenAbsent ? std::string("All MIDI inputs") : map.midiFilter);
            } else if (!status.midiError.empty()) {
                kit::cardNote(kit::Tone::Warning, status.midiError);
            }
            if (status.midiChosenAbsent) {
                kit::cardNote(kit::Tone::Warning, control::midiAbsentNotice(map.midiFilter));
            }
            if (!every) {
                if (kit::button("Listen to all inputs")) {
                    map.midiEnabled = true;
                    map.midiFilter = "*";
                    hub.applyIo();
                    if (onInputChanged) {
                        onInputChanged("*");
                    }
                }
                const ImVec2 lo = ImGui::GetItemRectMin();
                const ImVec2 hi = ImGui::GetItemRectMax();
                allInputsButton_ = {lo.x, lo.y, hi.x, hi.y};
                ImGui::SameLine(0.0f, 6.0f);
            }
            if (kit::button("Look again", {.icon = kit::icon::kAgain, .tooltip = "Opens MIDI again. With all inputs, a device that is plugged in is found by itself."})) {
                map.midiEnabled = true;
                hub.applyIo(); // reopens: every current source is connected again (and a new one appears)
            }
        }
        kit::endCard();
        kit::nextColumn();
        if (kit::beginCard({.id = "Messages", .title = "Messages", .state = {.text = std::to_string(status.midi.messages)}})) {
            kit::textRow("Put together", std::to_string(status.midi.coalesced), kit::Tone::Muted);
            kit::rowTip("Values of one knob that came too fast to use each of them");
            kit::textRow("Lost", std::to_string(status.midi.dropped), status.midi.dropped > 0 ? kit::Tone::Warning : kit::Tone::Muted);
            kit::textRow("Passed by", std::to_string(status.ignored), kit::Tone::Muted);
            kit::rowTip("From devices that are switched off");
            drawClockDevice(engine, onClockDeviceChanged, &clockBox_); // ADR-3359
        }
        kit::endCard();
        kit::endColumns();
    }

    if (devices.empty()) {
        kit::muted("No device has connected");
        return;
    }
    if (ImGui::BeginTable("##midi-devices", 7, kLines)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("On");
        ImGui::TableSetupColumn("Device", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Connection");
        ImGui::TableSetupColumn("Receiving");
        ImGui::TableSetupColumn("Channels 1 to 16");
        ImGui::TableSetupColumn("Messages");
        ImGui::TableSetupColumn("Clock");
        kit::headersRow();
        for (std::size_t i = 0; i < devices.size(); ++i) {
            const control::MidiDeviceSlot& d = devices[i];
            static const app::ControlHub::DeviceActivity none;
            const auto& a = i < activity.size() ? activity[i] : none;
            ImGui::PushID(static_cast<int>(i));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            bool on = hub.deviceEnabled(static_cast<std::uint16_t>(i));
            if (kit::check("##on", &on)) {
                std::vector<std::string> off = hub.disabledDevices();
                std::erase(off, d.id);
                if (!on) {
                    off.push_back(d.id);
                }
                hub.setDisabledDevices(off);
                if (onDisabledDevicesChanged) {
                    onDisabledDevicesChanged(off);
                }
            }
            if (ImGui::IsItemHovered()) {
                tooltip("Off: the Monitor shows it, and it moves nothing on this computer.");
            }
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(slotLabel(devices, i).c_str());
            if (ImGui::IsItemHovered()) {
                tooltip("%s%s", d.id.c_str(), d.virtualSource ? ", made by another program" : "");
            }
            ImGui::TableNextColumn();
            if (d.connected) {
                ImGui::TextUnformatted("Connected");
            } else {
                kit::muted("Not connected");
            }
            ImGui::TableNextColumn();
            // Receiving is about traffic, not connection: a connected keyboard nobody plays is not receiving.
            activityDot(now, a.lastSeconds);
            ImGui::SameLine();
            if (a.lastSeconds < 0.0) {
                kit::muted("Nothing yet");
            } else if (now - a.lastSeconds < 1.0) {
                ImGui::TextUnformatted("Receiving");
            } else {
                ImGui::TextDisabled("%.0f s ago", now - a.lastSeconds);
            }
            ImGui::TableNextColumn();
            {
                const float h = ImGui::GetTextLineHeight();
                const float cell = h * 0.7f;
                const ImVec2 at = ImGui::GetCursorScreenPos();
                ImDrawList* draw = ImGui::GetWindowDrawList();
                for (int c = 0; c < 16; ++c) {
                    const double last = a.channelSeconds[static_cast<std::size_t>(c)];
                    const double age = last < 0.0 ? 1e9 : now - last;
                    const float glow = age < 0.3 ? 1.0f : (age < 2.0 ? static_cast<float>(1.0 - (age - 0.3) / 1.7) * 0.6f : 0.0f);
                    const ImVec2 lo(at.x + static_cast<float>(c) * (cell + 2.0f), at.y + (h - cell) * 0.5f);
                    const ImU32 fill = last < 0.0 ? p.control : mixColour(p.raised, p.accent, glow);
                    draw->AddRectFilled(lo, ImVec2(lo.x + cell, lo.y + cell), fill, 2.0f);
                }
                ImGui::Dummy(ImVec2(16.0f * (cell + 2.0f), h));
                if (ImGui::IsItemHovered()) {
                    std::string used;
                    for (int c = 0; c < 16; ++c) {
                        if (a.channelSeconds[static_cast<std::size_t>(c)] >= 0.0) {
                            used += (used.empty() ? "" : ", ") + std::to_string(c + 1);
                        }
                    }
                    tooltip("Heard on: %s", used.empty() ? "none yet" : used.c_str());
                }
            }
            ImGui::TableNextColumn();
            ImGui::Text("%llu", static_cast<unsigned long long>(a.messages));
            ImGui::TableNextColumn();
            ImGui::Text("%llu", static_cast<unsigned long long>(a.clock));
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

} // namespace avgen::ui
