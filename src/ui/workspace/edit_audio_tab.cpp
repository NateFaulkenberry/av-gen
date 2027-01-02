#include "ui/workspace/edit_audio_tab.hpp"

#include "contact/rules.hpp"
#include "ui/edit/transport_logic.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/kit/controls.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <span>

namespace avgen::ui::workspace {

namespace tool = avgen::ui::session::tool;
using nlohmann::json;

namespace {

// Names say what a stem plays in lower case ("drums"); a line starts with a capital.
std::string capital(std::string text) {
    if (!text.empty()) {
        text[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(text[0])));
    }
    return text;
}

} // namespace

AudioTab::AudioTab(TabEnv env) : env_(std::move(env)), editor_(*env_.client) {}

void AudioTab::reset() {
    stemsParsed_.reset();
    mainParsed_.reset();
    docParsed_.reset();
    stems_.clear();
    main_ = {};
    doc_ = {};
    docKnown_ = false;
    target_ = {};
    shown_ = {};
    meterGate_.reset();
    editor_.clear();
}

void AudioTab::readAll(Clock::time_point) {
    session::ReadCache& cache = *env_.cache;
    const session::RevisionKey key = cache.key();
    stems_ = stemsParsed_.get(cache.read(tool::audio_list_stems, json::object(), session::Refetch::OnProject), key,
                              [](const json& r) { return edit::parseStems(r); });
    main_ = mainParsed_.get(cache.read(tool::sequence_get_state, json{{"limit", 1}}, session::Refetch::Watched), key,
                            [](const json& r) { return edit::parseMainTrack(r); });
    // The feeds, the tempo override and the beat anchor: `audio.get_feeds` (ADR-2434), a light Read the live policy
    // allows in a show, so the controls are known whenever the project is.
    const auto read = cache.read(tool::audio_get_feeds, json::object(), session::Refetch::OnProject);
    doc_ = docParsed_.get(read, key, [](const json& r) { return edit::parseAudioFeeds(r); });
    docKnown_ = docParsed_.has() && read.value != nullptr;
}

void AudioTab::pollMeters(Clock::time_point now) {
    if (meterCall_.valid() && meterCall_.done()) {
        if (meterCall_.result().success) {
            target_ = edit::parseMeters(meterCall_.result().result);
        }
        meterCall_ = {};
    }
    if (meterGate_.due(now) && !(meterCall_.valid() && meterCall_.pending())) {
        ++meterPolls_;
        meterCall_ = env_.client->call(tool::audio_get_analysis, json::object());
    }
    const double dt = lastFrame_.time_since_epoch().count() == 0 ? 0.0 : std::chrono::duration<double>(now - lastFrame_).count();
    lastFrame_ = now;
    edit::Meters heard = target_;
    if (env_.soundRunning && !env_.soundRunning()) {
        heard.bands = {}; // paused or stopped: the meters fall to empty and stay there
        heard.rms = 0.0f;
        heard.peak = 0.0f;
    }
    shown_ = edit::meterStep(shown_, heard, dt);
}

void AudioTab::patch(const std::string& label, json ops, Clock::time_point now) {
    if (ops.is_array() && ops.empty()) {
        return;
    }
    const session::Gate gate = edit::wrappedGate(env_.store->availability, tool::document_patch);
    const edit::EditOutcome out = editor_.patch(gate, label, std::move(ops));
    note_.set(out.ok ? label + ". Cmd+Z takes it back." : out.say, out.ok, now);
}

// A numeric drag field that commits once on release. Returns true when a value is due (in `committed`).
bool AudioTab::numberField(const std::string& id, const char* format, double current, double speed, double lo, double hi,
                           float width, bool enabled, const session::Gate& gate, Clock::time_point now, double& committed) {
    double shown = fields_.shown(id, current, now);
    auto v = static_cast<float>(shown);
    ImGui::BeginDisabled(!enabled);
    ImGui::SetNextItemWidth(width);
    ImGui::PushFont(kit::monoFont(), kit::metrics().fontMono);
    const bool changed = ImGui::DragFloat(("##" + id).c_str(), &v, static_cast<float>(speed), static_cast<float>(lo),
                                          static_cast<float>(hi), format);
    const bool activated = ImGui::IsItemActivated();
    const bool deactivated = ImGui::IsItemDeactivated();
    ImGui::PopFont();
    ImGui::EndDisabled();
    if (!enabled && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        kit::gateTooltip(gate);
    }
    if (activated) {
        fields_.begin(id, current);
    }
    if (changed) {
        fields_.move(id, static_cast<double>(v));
    }
    if (fields_.editing() == id && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        fields_.cancel(id); // Esc: nothing is committed, the value goes back
        ImGui::ClearActiveID();
        return false;
    }
    if (deactivated) {
        if (const auto due = fields_.end(id, current, now)) {
            committed = *due;
            return true;
        }
    }
    return false;
}

void AudioTab::importStem(const std::string& path, Clock::time_point now) {
    const std::string key = edit::stemKeyFromFile(path, stems_);
    const std::string label = "Import stem " + key;
    const session::Gate gate = env_.store->availability.gate(tool::audio_import_stem);
    // One undoable call (ADR-2434). A file name already in the project's assets is copied as name-2, never over it.
    (void)editor_.single(gate, label, tool::audio_import_stem, json{{"file", path}, {"key", key}}, [this, path](const edit::EditOutcome& out) {
        const std::string landed = out.ok && out.result.is_object() && out.result.value("key", std::string{}).size() > 0
                                       ? out.result.value("key", std::string{}) : std::string{};
        note_.set(out.ok ? fmt::format("Imported {} as the stem \"{}\". Cmd+Z takes it back.", edit::fileName(path), landed) : out.say, out.ok, Clock::now());
    });
}

void AudioTab::importMain(const std::string& path, Clock::time_point now) {
    (void)now;
    const session::Gate gate = env_.store->availability.gate(tool::asset_import_audio);
    (void)editor_.single(gate, "Import main track", tool::asset_import_audio, json{{"file", path}}, [this, path](const edit::EditOutcome& out) {
        note_.set(out.ok ? fmt::format("Main track is now {}. Cmd+Z takes it back.", edit::fileName(path)) : out.say, out.ok, Clock::now());
    });
}

void AudioTab::drawMain(Clock::time_point now) {
    const session::AvailabilityCache& av = env_.store->availability;
    const bool named = main_.hasAudio || !main_.setAside.empty();
    std::string facts = "No main track";
    if (main_.hasAudio) {
        facts = edit::clockText(main_.durationSeconds) + ", main track";
        if (main_.tempoBpm > 0.0) {
            facts += fmt::format(", {:.1f} BPM, {} beats", main_.tempoBpm, main_.beatCount);
        }
    } else if (named) {
        facts = "Main track, not in use while live input is on";
    }
    const session::Gate pick = av.gate(tool::asset_import_audio);
    const session::Gate pickStem = av.gate(tool::audio_import_stem);
    const session::Gate remove = named ? edit::wrappedGate(av, tool::document_patch)
                                       : session::Gate{session::GateState::Disabled, "The project has no main track", {}};
    const float side = kit::metrics().fieldHeight;
    const float buttons = kit::buttonSize("Import main track...").x + kit::buttonSize("Import stem...").x + kit::metrics().itemSpacingX;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float midY = at.y + side * 0.5f;
    kit::markAt(ImGui::GetWindowDrawList(), ImVec2(at.x + 8.0f, midY), kit::icon::kMusic, palette().textMuted);
    ImGui::SetCursorScreenPos(ImVec2(at.x + 24.0f, at.y));
    const float room = std::max(60.0f, ImGui::GetContentRegionAvail().x - buttons - side - 3.0f * kit::metrics().itemSpacingX);
    const auto wide = [](std::string_view t) { return ImGui::CalcTextSize(t.data(), t.data() + t.size()).x; };
    float x = at.x + 24.0f;
    const float end = x + room;
    if (named) {
        const std::string file = main_.hasAudio ? (main_.file.empty() ? std::string("The project's song") : main_.file) : main_.setAside;
        const std::string shown = kit::ellipsize(file, room, wide);
        kit::textAt(ImGui::GetWindowDrawList(), x, midY, shown, palette().text);
        x += wide(shown) + 8.0f;
    }
    if (end - x > 40.0f) {
        const std::string shown = kit::ellipsize(facts, end - x, wide);
        kit::textAt(ImGui::GetWindowDrawList(), x, midY, shown, palette().textMuted);
        x += wide(shown) + 8.0f;
    }
    ImGui::Dummy(ImVec2(std::max(1.0f, x - at.x - 24.0f - 8.0f), side));
    if (ImGui::IsItemHovered()) {
        ui::tooltip("%s", (main_.hasAudio && !main_.tempoSource.empty() ? facts + "\nTempo: " + main_.tempoSource : facts).c_str());
    }
    ImGui::SameLine();
    if (kit::iconButton("Remove main track", kit::icon::kTrash, "Remove the main track", remove, palette().textMuted, ImVec2(side, side))) {
        // The document holds `audio` or `audioClips`, never both: whichever it is goes, and an empty list is written.
        patch("Removed the main track",
              json::array({json{{"op", "add"}, {"path", "/assets/audio"}, {"value", nullptr}},
                           json{{"op", "remove"}, {"path", "/assets/audio"}},
                           json{{"op", "add"}, {"path", "/assets/audioClips"}, {"value", json::array()}}}),
              now);
    }
    kit::sameLineRight(buttons);
    const auto ask = [this](std::optional<std::string>& into) {
        picking_ = true;
        env_.pickAudioFile([this, &into](std::string path) {
            picking_ = false;
            if (!path.empty()) {
                into = std::move(path);
            }
        });
    };
    if (kit::button("Import main track...", {}, pick) && env_.pickAudioFile && !picking_) {
        ask(pickedMain_);
    }
    ImGui::SameLine();
    if (kit::button("Import stem...", {}, pickStem) && env_.pickAudioFile && !picking_) {
        ask(pickedStem_);
    }
    (void)now;
}

void AudioTab::drawMeters(Clock::time_point) {
    const Palette& p = palette();
    if (!shown_.hasAudio && !target_.hasAudio) {
        kit::muted(target_.hasFrame ? "No audio in this project." : "Listening...");
        return;
    }
    const auto line = [](const char* label, float value, ImU32 colour) {
        (void)kit::fieldRow(capital(label));
        kit::meter(value, fmt::format("{:.2f}", value), colour);
    };
    line("level", shown_.rms, 0);
    line("peak", shown_.peak, shown_.peak > 0.97f ? p.error : 0);
    for (std::size_t i = 0; i < shown_.bands.size(); ++i) {
        line(edit::kBandNames[i], shown_.bands[i], 0);
    }
    (void)kit::fieldRow("Beat");
    kit::monoText(fmt::format("{:5.1f} BPM  {:3.0f}%  at {}", target_.tempoBpm, target_.beatPhase * 100.0, edit::clockText(target_.timeSeconds)));
    if (const std::string meter = edit::meterText(target_); !meter.empty()) {
        kit::muted(capital(meter), true);
    }
}

void AudioTab::drawContactSounds(Clock::time_point now) {
    const ContactSoundFacts facts = env_.contactSounds ? env_.contactSounds() : ContactSoundFacts{};
    const session::Gate gate = !facts.ruled ? session::Gate{session::GateState::Disabled, "No contact in this scene plays a sound", {}}
                                            : env_.store->availability.gate(tool::contact_set_sound);
    const auto set = [&](const std::string& label, json args) {
        (void)editor_.single(gate, label, tool::contact_set_sound, std::move(args), [this, label](const edit::EditOutcome& out) {
            note_.set(out.ok ? label + ". Cmd+Z takes it back." : out.say, out.ok, Clock::now());
        });
    };
    ImGui::PushID("contactSounds");
    bool on = facts.on;
    ImGui::BeginDisabled(!gate.enabled());
    if (kit::check("Play contact sounds", &on)) {
        set(on ? "Contact sounds on" : "Contact sounds off", json{{"on", on}});
    }
    ImGui::EndDisabled();
    if (!gate.enabled() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        kit::gateTooltip(gate);
    }
    (void)kit::fieldRow("Level");
    const session::Gate levelGate = gate.enabled() && !facts.on ? session::Gate{session::GateState::Disabled, "Contact sounds are off", {}} : gate;
    double due = 0.0;
    if (numberField("contactSounds.level", "%.0f dB", facts.level, 0.2, contact::kSoundLevelLeast, 0.0, -1.0f, levelGate.enabled(), levelGate, now, due)) {
        due = std::round(due);
        set(fmt::format("Contact sounds {:.0f} dB", due), json{{"level", due}});
    }
    // Its line keeps its place, said or not.
    if (facts.ruled && facts.on && facts.track == ContactSoundFacts::Track::Making) {
        kit::cardNote(kit::Tone::Muted, "Being made; silent until then");
    } else if (facts.ruled && facts.on && facts.track == ContactSoundFacts::Track::Failed) {
        kit::cardNote(kit::Tone::Warning, "They could not be made, so they are silent");
    } else {
        ImGui::Dummy(ImVec2(1.0f, ImGui::GetTextLineHeight() + 4.0f));
    }
    ImGui::PopID();
}

void AudioTab::drawStems(Clock::time_point now) {
    const session::AvailabilityCache& av = env_.store->availability;
    const session::Gate editGate = edit::wrappedGate(av, tool::document_patch);
    const session::Gate removeGate = av.gate(tool::audio_remove_stem);
    if (stems_.empty()) {
        kit::muted("No stems");
        return;
    }
    constexpr ImGuiTableFlags flags = ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoBordersInBody | ImGuiTableFlags_NoPadOuterX;
    if (!ImGui::BeginTable("##stems", 8, flags)) {
        return;
    }
    const float side = kit::metrics().valueAction;
    ImGui::TableSetupColumn("Stem", ImGuiTableColumnFlags_WidthStretch, 2.2f);
    ImGui::TableSetupColumn("Level", ImGuiTableColumnFlags_WidthStretch, 1.3f);
    ImGui::TableSetupColumn("Is the", ImGuiTableColumnFlags_WidthStretch, 1.3f);
    ImGui::TableSetupColumn("Gain", ImGuiTableColumnFlags_WidthStretch, 1.1f);
    ImGui::TableSetupColumn("Moved by", ImGuiTableColumnFlags_WidthStretch, 1.1f);
    ImGui::TableSetupColumn("Drives", ImGuiTableColumnFlags_WidthStretch, 1.4f);
    ImGui::TableSetupColumn("State", ImGuiTableColumnFlags_WidthStretch, 1.5f);
    ImGui::TableSetupColumn("##buttons", ImGuiTableColumnFlags_WidthFixed, 2.0f * side + 4.0f);
    kit::headersRow();
    const bool canEdit = editGate.enabled();
    for (const edit::StemRow& s : stems_) {
        ImGui::PushID(s.key.c_str());
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::BeginDisabled(!canEdit);
        ImGui::SetNextItemWidth(-FLT_MIN);
        char buf[96];
        std::snprintf(buf, sizeof(buf), "%s", s.label.c_str());
        const bool typed = ImGui::InputText("##label", buf, sizeof(buf), ImGuiInputTextFlags_EnterReturnsTrue);
        const bool left = ImGui::IsItemDeactivatedAfterEdit();
        ImGui::EndDisabled();
        if (!canEdit && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            kit::gateTooltip(editGate);
        }
        if ((typed || left) && std::string(buf) != s.label && buf[0] != '\0') {
            patch("Rename stem " + s.key, edit::stemFieldPatch(s.index, s.key, "label", std::string(buf)), now);
        }
        ImGui::TableNextColumn();
        // What is heard from this stem now: its loudness through its gain while the transport plays; nothing otherwise.
        {
            const std::optional<double> level = env_.stemMeter ? env_.stemMeter(s.key, s.gainDb) : std::nullopt;
            ImGui::SetNextItemWidth(-FLT_MIN);
            kit::meter(static_cast<float>(level.value_or(0.0)));
        }

        ImGui::TableNextColumn();
        ImGui::BeginDisabled(!canEdit);
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (kit::beginCombo("##role", s.role.c_str())) {
            for (const char* role : edit::kStemRoles) {
                if (ImGui::Selectable(role, s.role == role) && s.role != role) {
                    patch(fmt::format("Stem {} role: {}", s.key, role), edit::stemFieldPatch(s.index, s.key, "role", role), now);
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (!canEdit && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            kit::gateTooltip(editGate);
        }

        ImGui::TableNextColumn();
        double due = 0.0;
        if (numberField("gain." + s.key, "%.1f dB", s.gainDb, 0.1, edit::kMinGainDb, edit::kMaxGainDb, -FLT_MIN, canEdit, editGate, now, due)) {
            patch(fmt::format("Stem {} gain {:+.1f} dB", s.key, edit::clampGainDb(due)),
                  edit::stemFieldPatch(s.index, s.key, "gainDb", edit::clampGainDb(due)), now);
        }
        ImGui::TableNextColumn();
        if (numberField("offset." + s.key, "%.2f s", s.offsetSeconds, 0.01, -3600.0, 3600.0, -FLT_MIN, canEdit, editGate, now, due)) {
            patch(fmt::format("Stem {} offset {:.2f} s", s.key, due), edit::stemFieldPatch(s.index, s.key, "offset", std::round(due * 1000.0) / 1000.0), now);
        }
        ImGui::TableNextColumn();
        kit::row();
        kit::fitText(capital(edit::feedsOfStem(doc_, s.key).empty() ? "nothing" : edit::feedsOfStem(doc_, s.key)), palette().textMuted);
        ImGui::TableNextColumn();
        kit::row();
        kit::fitText(!s.analysed ? std::string("Not read yet") : s.silent ? std::string("Silent") : fmt::format("{}, {} signals", edit::clockText(s.durationSeconds), s.signalCount),
                     !s.analysed || s.silent ? palette().warning : palette().textMuted);
        if (!s.diagnostic.empty() && ImGui::IsItemHovered()) {
            tooltipUnformatted(s.diagnostic.c_str());
        }
        ImGui::TableNextColumn();
        // Which file it is, and its details in the inspector.
        const std::string about = fmt::format("{}\nShow its details", s.file.empty() ? s.key : s.file);
        if (kit::iconButton("Details", kit::icon::kInfo, about.c_str(), session::Gate::ok(), palette().textMuted) && env_.selectStem) {
            env_.selectStem(s.key);
        }
        ImGui::SameLine(0.0f, 4.0f);
        if (kit::iconButton("Remove", kit::icon::kTrash, "Remove this stem", removeGate, palette().textMuted)) {
            // No confirmation (ADR-2434): the removal is one undoable edit, and Cmd+Z brings the stem back.
            const std::string key = s.key;
            (void)editor_.single(removeGate, "Remove stem " + key, tool::audio_remove_stem, json{{"key", key}}, [this, key](const edit::EditOutcome& out) {
                note_.set(out.ok ? fmt::format("Removed the stem \"{}\". Its routes now read 0. Cmd+Z takes it back.", key) : out.say, out.ok, Clock::now());
            });
        }
        ImGui::PopID();
    }
    ImGui::EndTable();
}

void AudioTab::drawFeeds(Clock::time_point now) {
    const session::Gate editGate = edit::wrappedGate(env_.store->availability, tool::document_patch);
    if (!docKnown_) {
        kit::muted("Reading the project...");
        return;
    }
    const std::vector<edit::FeedChoice> choices = edit::feedChoices(stems_);
    for (const edit::FeedInfo& f : edit::kFeeds) {
        ImGui::PushID(f.name);
        (void)kit::fieldRow(f.label);
        const auto it = doc_.feeds.find(f.name);
        const std::string current = it == doc_.feeds.end() ? "audio" : it->second;
        ImGui::BeginDisabled(!editGate.enabled());
        if (kit::beginCombo("##feed", edit::feedLabel(current, stems_).c_str())) {
            for (const edit::FeedChoice& c : choices) {
                if (ImGui::Selectable(c.label.c_str(), c.value == current) && c.value != current) {
                    patch(fmt::format("{} feed: {}", f.label, c.label), edit::feedPatch(doc_, f.name, c.value), now);
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (!editGate.enabled()) {
            kit::gateTooltip(editGate);
        } else {
            kit::rowTip(capital(f.what).c_str());
        }
        ImGui::PopID();
    }
}

void AudioTab::drawTempo(Clock::time_point now) {
    const session::Gate editGate = edit::wrappedGate(env_.store->availability, tool::document_patch);
    if (!docKnown_) {
        kit::muted("Reading the project...");
        return;
    }
    const bool enabled = editGate.enabled();
    const float side = kit::metrics().valueAction;
    (void)kit::fieldRow(doc_.hasTempo ? "Yours" : "Detected");
    double due = 0.0;
    const double bpmNow = doc_.hasTempo ? doc_.tempoBpm : main_.tempoBpm;
    ImGui::PushID("tempo");
    if (numberField("tempo.bpm", "%.2f BPM", bpmNow, 0.05, edit::kMinTempoBpm, edit::kMaxTempoBpm, std::max(60.0f, ImGui::GetContentRegionAvail().x - side - 4.0f), enabled, editGate, now, due) && due > 0.0) {
        patch(fmt::format("Tempo {:.2f} BPM", due), edit::tempoPatch(doc_, due), now);
    }
    ImGui::SameLine(0.0f, 4.0f);
    const session::Gate detectedGate = !enabled ? editGate
                                       : doc_.hasTempo ? session::Gate::ok()
                                                       : session::Gate{session::GateState::Disabled, "Already using the detected tempo", {}};
    if (kit::iconButton("Use detected", kit::icon::kReset, "Use the detected tempo", detectedGate, palette().textMuted)) {
        patch("Use detected tempo", edit::clearTempoPatch(doc_), now);
    }
    (void)kit::fieldRow("A beat is at");
    const session::Gate anchorGate = doc_.hasTempo ? editGate : session::Gate{session::GateState::Disabled, "Set a tempo first", {}};
    if (numberField("tempo.anchor", "%.3f s", doc_.anchor.value_or(0.0), 0.005, 0.0, 3600.0, std::max(60.0f, ImGui::GetContentRegionAvail().x - side - 4.0f), anchorGate.enabled(), anchorGate, now, due)) {
        patch(fmt::format("Beat anchor {:.3f} s", due), edit::anchorPatch(doc_, due), now);
    }
    ImGui::SameLine(0.0f, 4.0f);
    if (kit::iconButton("Mark at playhead", kit::icon::kTimeNote, "There is a beat at the playhead", anchorGate, palette().textMuted) && env_.playhead) {
        patch("Mark beat at playhead", edit::anchorPatch(doc_, env_.playhead()), now);
    }
    ImGui::PopID();
}

void AudioTab::draw(Clock::time_point now) {
    readAll(now);
    pollMeters(now);
    // A file the dialog picked since the last frame.
    if (pickedStem_) {
        const std::string path = std::move(*pickedStem_);
        pickedStem_.reset();
        importStem(path, now);
    }
    if (pickedMain_) {
        const std::string path = std::move(*pickedMain_);
        pickedMain_.reset();
        importMain(path, now);
    }
    drawMain(now);
    drawStems(now);
    if (const std::string* say = note_.live(now)) {
        kit::cardNote(note_.good ? kit::Tone::Good : kit::Tone::Warning, *say);
    }
    ImGui::Dummy(ImVec2(0.0f, 4.0f));
    // What else there is to hear and to steer by, in cards: one under another where there is no room.
    const float width = ImGui::GetContentRegionAvail().x;
    const int columns = width >= 960.0f ? 3 : width >= 560.0f ? 2 : 1;
    const std::array<float, 3> shares{1.0f, 1.0f, 1.0f};
    if (!kit::beginColumns("##sound", std::span(shares).first(static_cast<std::size_t>(columns)))) {
        return;
    }
    if (kit::beginCard({.id = "Contact sounds", .title = "Contact sounds"})) {
        drawContactSounds(now);
    }
    kit::endCard();
    if (kit::beginCard({.id = "Tempo", .title = "Tempo", .state = {.text = main_.tempoBpm > 0.0 ? fmt::format("{:.1f} BPM", doc_.hasTempo ? doc_.tempoBpm : main_.tempoBpm) : std::string{}}})) {
        drawTempo(now);
    }
    kit::endCard();
    if (columns > 1) {
        kit::nextColumn();
    }
    if (kit::beginCard({.id = "Drives", .title = "What drives what"})) {
        drawFeeds(now);
    }
    kit::endCard();
    if (columns > 2) {
        kit::nextColumn();
    }
    if (kit::beginCard({.id = "Heard now", .title = "Heard now"})) {
        drawMeters(now);
    }
    kit::endCard();
    kit::endColumns();
}

} // namespace avgen::ui::workspace
