#include "ui/workspace/edit_audio_tab.hpp"

#include "contact/rules.hpp"
#include "ui/edit/transport_logic.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/kit/controls.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cfloat>
#include <cmath>

namespace avgen::ui::workspace {

namespace tool = avgen::ui::session::tool;
using nlohmann::json;

namespace {

void muted(std::string_view text) {
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopStyleColor();
}

void sectionTitle(const char* text) {
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
}

// One horizontal meter: a trough, a fill, the label to its left and the value to its right.
void meterBar(const char* label, float value, float width, ImU32 fill) {
    const Palette& p = palette();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(64.0f);
    ImDrawList* list = ImGui::GetWindowDrawList();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetTextLineHeight() - 4.0f;
    const ImVec2 lo(at.x, at.y + 2.0f);
    list->AddRectFilled(lo, ImVec2(lo.x + width, lo.y + h), p.control, 2.0f);
    const float v = std::clamp(value, 0.0f, 1.0f);
    if (v > 0.0f) {
        list->AddRectFilled(lo, ImVec2(lo.x + width * v, lo.y + h), fill, 2.0f);
    }
    ImGui::Dummy(ImVec2(width, ImGui::GetTextLineHeight()));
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
    const bool changed = ImGui::DragFloat(("##" + id).c_str(), &v, static_cast<float>(speed), static_cast<float>(lo),
                                          static_cast<float>(hi), format);
    const bool activated = ImGui::IsItemActivated();
    const bool deactivated = ImGui::IsItemDeactivated();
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
    ImGui::AlignTextToFramePadding();
    muted("Main track");
    ImGui::SameLine();
    if (main_.hasAudio) {
        ImGui::TextUnformatted(main_.file.empty() ? "(loaded)" : main_.file.c_str());
        ImGui::SameLine();
        muted(fmt::format("{}  {} beats", edit::clockText(main_.durationSeconds), main_.beatCount));
        if (main_.tempoBpm > 0.0) {
            ImGui::SameLine();
            muted(fmt::format("{:.1f} BPM{}{}", main_.tempoBpm, main_.tempoSource.empty() ? "" : " (", main_.tempoSource.empty() ? "" : main_.tempoSource + ")"));
        }
    } else if (!main_.setAside.empty()) {
        ImGui::TextUnformatted(main_.setAside.c_str());
        ImGui::SameLine();
        muted("not in use (live input)");
    } else {
        muted("none");
    }
    ImGui::SameLine(0.0f, 24.0f);
    const session::Gate pick = av.gate(tool::asset_import_audio);
    if (kit::gatedButton("Import main track...", pick) && env_.pickAudioFile && !picking_) {
        picking_ = true;
        env_.pickAudioFile([this](std::string path) {
            picking_ = false;
            if (!path.empty()) {
                pickedMain_ = std::move(path);
            }
        });
    }
    ImGui::SameLine();
    const session::Gate remove = main_.hasAudio || !main_.setAside.empty()
                                     ? edit::wrappedGate(av, tool::document_patch)
                                     : session::Gate{session::GateState::Disabled, "The project has no main track", {}};
    if (kit::gatedButton("Remove main track", remove)) {
        // The document holds `audio` or `audioClips`, never both: whichever it is goes, and an empty list is written.
        patch("Removed the main track",
              json::array({json{{"op", "add"}, {"path", "/assets/audio"}, {"value", nullptr}},
                           json{{"op", "remove"}, {"path", "/assets/audio"}},
                           json{{"op", "add"}, {"path", "/assets/audioClips"}, {"value", json::array()}}}),
              now);
    }
    ImGui::SameLine();
    const session::Gate pickStem = av.gate(tool::audio_import_stem);
    if (kit::gatedButton("Import stem...", pickStem) && env_.pickAudioFile && !picking_) {
        picking_ = true;
        env_.pickAudioFile([this](std::string path) {
            picking_ = false;
            if (!path.empty()) {
                pickedStem_ = std::move(path);
            }
        });
    }
    (void)now;
}

void AudioTab::drawMeters(Clock::time_point) {
    const Palette& p = palette();
    sectionTitle("Meters (what the analyser hears now)");
    if (!shown_.hasAudio && !target_.hasAudio) {
        muted(target_.hasFrame ? "No audio in this project." : "Waiting for the analyser...");
        return;
    }
    const float width = std::max(80.0f, std::min(200.0f, ImGui::GetContentRegionAvail().x * 0.2f));
    ImGui::BeginGroup();
    for (std::size_t i = 0; i < shown_.bands.size(); ++i) {
        meterBar(edit::kBandNames[i], shown_.bands[i], width, p.accent);
    }
    ImGui::EndGroup();
    ImGui::SameLine(0.0f, 32.0f);
    ImGui::BeginGroup();
    meterBar("level", shown_.rms, width, p.success);
    meterBar("peak", shown_.peak, width, shown_.peak > 0.97f ? p.error : p.success);
    ImGui::AlignTextToFramePadding();
    muted(fmt::format("tempo {:.1f} BPM   beat {:.0f}%   at {}", target_.tempoBpm, target_.beatPhase * 100.0, edit::clockText(target_.timeSeconds)));
    if (const std::string meter = edit::meterText(target_); !meter.empty()) {
        muted(meter);
    }
    ImGui::EndGroup();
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
    sectionTitle("Contact sounds");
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
    ImGui::SameLine(0.0f, 24.0f);
    ImGui::AlignTextToFramePadding();
    muted("Level");
    ImGui::SameLine();
    const session::Gate levelGate = gate.enabled() && !facts.on ? session::Gate{session::GateState::Disabled, "Contact sounds are off", {}} : gate;
    double due = 0.0;
    if (numberField("contactSounds.level", "%.0f dB", facts.level, 0.2, contact::kSoundLevelLeast, 0.0, 110.0f, levelGate.enabled(), levelGate, now, due)) {
        due = std::round(due);
        set(fmt::format("Contact sounds {:.0f} dB", due), json{{"level", due}});
    }
    ImGui::SameLine(0.0f, 24.0f);
    ImGui::AlignTextToFramePadding();
    if (!facts.ruled || !facts.on) {
        muted("");
    } else if (facts.track == ContactSoundFacts::Track::Making) {
        muted("Making the sounds for this version of the scene. They are silent until it is done.");
    } else if (facts.track == ContactSoundFacts::Track::Failed) {
        ImGui::PushStyleColor(ImGuiCol_Text, palette().warning);
        ImGui::TextUnformatted("The sounds could not be made, so they are silent.");
        ImGui::PopStyleColor();
    } else {
        muted("");
    }
    ImGui::PopID();
}

void AudioTab::drawStems(Clock::time_point now) {
    const session::AvailabilityCache& av = env_.store->availability;
    const session::Gate editGate = edit::wrappedGate(av, tool::document_patch);
    const session::Gate removeGate = av.gate(tool::audio_remove_stem);
    sectionTitle(fmt::format("Stems ({})", stems_.size()).c_str());
    if (stems_.empty()) {
        muted("No stems. A stem is one part of the song (drums, bass...) the analyser reads beside the mix, never played.");
        return;
    }
    constexpr ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV;
    if (!ImGui::BeginTable("##stems", 8, flags)) {
        return;
    }
    ImGui::TableSetupColumn("Stem", ImGuiTableColumnFlags_WidthStretch, 2.4f);
    ImGui::TableSetupColumn("Level", ImGuiTableColumnFlags_WidthStretch, 1.2f);
    ImGui::TableSetupColumn("Role", ImGuiTableColumnFlags_WidthStretch, 1.2f);
    ImGui::TableSetupColumn("Gain dB", ImGuiTableColumnFlags_WidthStretch, 1.4f);
    ImGui::TableSetupColumn("Offset s", ImGuiTableColumnFlags_WidthStretch, 1.4f);
    ImGui::TableSetupColumn("Feeds", ImGuiTableColumnFlags_WidthStretch, 1.4f);
    ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthStretch, 2.0f);
    ImGui::TableSetupColumn("##remove", ImGuiTableColumnFlags_WidthFixed, 70.0f);
    ImGui::TableHeadersRow();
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
        // The key and file: a click selects the stem, and the inspector shows its details.
        if (ImGui::Selectable(fmt::format("{}  {}##select", s.key, s.file).c_str(), false) && env_.selectStem) {
            env_.selectStem(s.key);
        }

        ImGui::TableNextColumn();
        // What is heard from this stem now: its loudness through its gain while the transport plays; nothing otherwise.
        {
            const std::optional<double> level = env_.stemMeter ? env_.stemMeter(s.key, s.gainDb) : std::nullopt;
            ImGui::ProgressBar(static_cast<float>(level.value_or(0.0)), ImVec2(-1.0f, ImGui::GetTextLineHeight()),
                               level ? "" : "--");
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
        const std::string feeds = edit::feedsOfStem(doc_, s.key);
        muted(feeds.empty() ? "-" : feeds);
        ImGui::TableNextColumn();
        if (!s.analysed) {
            ImGui::PushStyleColor(ImGuiCol_Text, palette().warning);
            ImGui::TextUnformatted("not analysed");
            ImGui::PopStyleColor();
        } else if (s.silent) {
            ImGui::PushStyleColor(ImGuiCol_Text, palette().warning);
            ImGui::TextUnformatted("silent");
            ImGui::PopStyleColor();
        } else {
            muted(fmt::format("{} · {} signals", edit::clockText(s.durationSeconds), s.signalCount));
        }
        if (!s.diagnostic.empty() && ImGui::IsItemHovered()) {
            tooltipUnformatted(s.diagnostic.c_str());
        }
        ImGui::TableNextColumn();
        if (kit::gatedButton("Remove", removeGate)) {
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
    sectionTitle("Feeds (which part of the song drives what)");
    if (!docKnown_) {
        muted("Reading the project...");
        return;
    }
    const std::vector<edit::FeedChoice> choices = edit::feedChoices(stems_);
    constexpr ImGuiTableFlags flags = ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV;
    if (!ImGui::BeginTable("##feeds", 3, flags)) {
        return;
    }
    ImGui::TableSetupColumn("Feed", ImGuiTableColumnFlags_WidthStretch, 1.2f);
    ImGui::TableSetupColumn("From", ImGuiTableColumnFlags_WidthStretch, 1.8f);
    ImGui::TableSetupColumn("Drives", ImGuiTableColumnFlags_WidthStretch, 3.0f);
    for (const edit::FeedInfo& f : edit::kFeeds) {
        ImGui::PushID(f.name);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(f.label);
        ImGui::TableNextColumn();
        const auto it = doc_.feeds.find(f.name);
        const std::string current = it == doc_.feeds.end() ? "audio" : it->second;
        ImGui::BeginDisabled(!editGate.enabled());
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (kit::beginCombo("##feed", edit::feedLabel(current, stems_).c_str())) {
            for (const edit::FeedChoice& c : choices) {
                if (ImGui::Selectable(c.label.c_str(), c.value == current) && c.value != current) {
                    patch(fmt::format("{} feed: {}", f.label, c.label), edit::feedPatch(doc_, f.name, c.value), now);
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (!editGate.enabled() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            kit::gateTooltip(editGate);
        }
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        muted(f.what);
        ImGui::PopID();
    }
    ImGui::EndTable();
}

void AudioTab::drawTempo(Clock::time_point now) {
    const session::Gate editGate = edit::wrappedGate(env_.store->availability, tool::document_patch);
    sectionTitle("Tempo");
    if (!docKnown_) {
        muted("Reading the project...");
        return;
    }
    const bool enabled = editGate.enabled();
    ImGui::AlignTextToFramePadding();
    muted(doc_.hasTempo ? "Your tempo" : fmt::format("Detected {:.1f} BPM", main_.tempoBpm));
    ImGui::SameLine(180.0f);
    double due = 0.0;
    const double bpmNow = doc_.hasTempo ? doc_.tempoBpm : main_.tempoBpm;
    ImGui::PushID("tempo");
    if (numberField("tempo.bpm", "%.2f BPM", bpmNow, 0.05, edit::kMinTempoBpm, edit::kMaxTempoBpm, 110.0f, enabled, editGate, now, due) && due > 0.0) {
        patch(fmt::format("Tempo {:.2f} BPM", due), edit::tempoPatch(doc_, due), now);
    }
    ImGui::SameLine();
    const session::Gate detectedGate = !enabled ? editGate
                                       : doc_.hasTempo ? session::Gate::ok()
                                                       : session::Gate{session::GateState::Disabled, "Already using the detected tempo", {}};
    if (kit::gatedButton("Use detected", detectedGate)) {
        patch("Use detected tempo", edit::clearTempoPatch(doc_), now);
    }
    ImGui::SameLine(0.0f, 24.0f);
    ImGui::AlignTextToFramePadding();
    muted("Beat anchor");
    ImGui::SameLine();
    const session::Gate anchorGate = doc_.hasTempo ? editGate : session::Gate{session::GateState::Disabled, "Set a tempo first: the anchor belongs to it", {}};
    if (numberField("tempo.anchor", "%.3f s", doc_.anchor.value_or(0.0), 0.005, 0.0, 3600.0, 110.0f, anchorGate.enabled(), anchorGate, now, due)) {
        patch(fmt::format("Beat anchor {:.3f} s", due), edit::anchorPatch(doc_, due), now);
    }
    ImGui::SameLine();
    if (kit::gatedButton("Mark at playhead", anchorGate) && env_.playhead) {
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
    if (const std::string* say = note_.live(now)) {
        ImGui::SameLine(0.0f, 24.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, note_.good ? palette().success : palette().warning);
        ImGui::TextUnformatted(say->c_str());
        ImGui::PopStyleColor();
    }
    drawMeters(now);
    drawContactSounds(now);
    drawStems(now);
    drawFeeds(now);
    drawTempo(now);
}

} // namespace avgen::ui::workspace
