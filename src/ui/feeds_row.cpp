#include "ui/feeds_row.hpp"

#include "app/engine.hpp"
#include "ui/kit/page.hpp"
#include "ui/style.hpp"

#include <imgui.h>

#include <algorithm>
#include <string>
#include <vector>

namespace avgen::ui {

namespace {

// The keys a feed can name now: the roles the sources have (ADR-1630: "role.<role>"), then the stems, then (while an
// input is open) the input sources not already listed.
std::vector<std::string> feedKeys(const app::Engine& engine) {
    std::vector<std::string> keys;
    const auto add = [&](const std::string& k) {
        if (std::find(keys.begin(), keys.end(), k) == keys.end()) {
            keys.push_back(k);
        }
    };
    for (const auto& stem : engine.stems()) {
        add(audio::roleFeedKey(stem.source.role));
    }
    if (engine.audioInput() != nullptr) {
        for (const auto& source : engine.inputSources()) {
            add(audio::roleFeedKey(source.role));
        }
    }
    std::sort(keys.begin(), keys.end(), [](const std::string& a, const std::string& b) {
        return *audio::feedRole(a) < *audio::feedRole(b);
    });
    for (const auto& stem : engine.stems()) {
        add(stem.source.key);
    }
    if (engine.audioInput() != nullptr) {
        for (const auto& source : engine.inputSources()) {
            add(source.key);
        }
    }
    return keys;
}

// How a feed key reads in a combo: a key as it is, a role reference as "role: drums".
std::string display(const std::string& key) {
    if (const auto role = audio::feedRole(key)) {
        return std::string("role: ") + audio::sourceRoleName(*role);
    }
    if (audio::feedIsContact(key)) {
        return "contacts: " + key.substr(8);
    }
    return key;
}

// One combo. `custom` shows "custom" as the preview (per-class hit feeds). Returns whether `key` changed.
bool feedCombo(const char* label, std::string& key, const std::vector<std::string>& keys, bool custom,
               const app::Engine& engine, bool rows) {
    std::string preview = custom ? std::string("custom") : key.empty() ? std::string("Main mix") : display(key);
    if (!key.empty() && !custom) {
        const app::Engine::FeedState st = engine.feedState(key);
        if (!st.resolved) {
            preview += " (missing)";
        } else if (!st.active) {
            preview += " (inactive)";
        }
    }
    bool changed = false;
    bool open = false;
    if (rows) {
        kit::fieldRow(label);
        open = kit::beginCombo((std::string("##") + label).c_str(), preview);
    } else {
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 6.5f);
        open = ImGui::BeginCombo(label, preview.c_str());
    }
    if (open) {
        if (ImGui::Selectable("Main mix", key.empty() && !custom)) {
            changed = !key.empty() || custom;
            key.clear();
        }
        for (const std::string& k : keys) {
            if (ImGui::Selectable(display(k).c_str(), key == k && !custom)) {
                changed = key != k || custom;
                key = k;
            }
        }
        ImGui::EndCombo();
    }
    return changed;
}

void drawFeeds(app::Engine& engine, bool rows) {
    // What a choice does: in a card in plain words, in the row with the signals it feeds.
    const auto tip = [rows](const char* plain, const char* signals) {
        if (ImGui::IsItemHovered()) {
            tooltipUnformatted(rows ? plain : signals);
        }
    };
    const auto next = [rows] {
        if (!rows) {
            ImGui::SameLine();
        }
    };
    const std::vector<std::string> keys = feedKeys(engine);
    audio::Feeds feeds = engine.feeds();
    if (keys.empty() && feeds.empty()) {
        return;
    }
    bool changed = false;
    if (!rows) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Feeds");
    }
    if (!rows && ImGui::IsItemHovered()) {
        tooltip("Which source drives a loaded song's beat clock (beat.*, bars, music.*) and feeds response.*: the hits (low, "
                "onset) and the levels (bass, level, sustain, ...). The main mix works for every project. A role names "
                "the first source of that role, whatever its key. An inactive source feeds nothing; a missing one "
                "falls back to the mix.");
    }
    next();
    changed |= feedCombo("Beat", feeds.beat, keys, false, engine, rows);
    tip("The sound a song's beat is found in. A clean kick or drum bus gives a steadier beat than a full mix. Live, the beat is "
        "the MIDI clock's or the tempo set here.",
        "A loaded song's beat clock from this stem: a clean kick or drum bus gives a steadier grid than a "
        "full mix. Live, the beat is the MIDI clock or the transport's tempo.");
    next();
    const bool custom = std::any_of(feeds.hit.begin(), feeds.hit.end(), [](const auto& h) { return h.has_value(); });
    if (feedCombo("Hits", feeds.hits, keys, custom, engine, rows)) {
        feeds.hit = {};
        changed = true;
    }
    if (ImGui::IsItemHovered()) {
        if (custom) {
            std::string list;
            for (std::size_t k = 0; k < feeds.hit.size(); ++k) {
                list += std::string(audio::kFeedHitNames[k]) + ": " +
                        (feeds.hitSource(k).empty() ? std::string("main mix") : display(feeds.hitSource(k))) +
                        "\n";
            }
            tooltip("Per class (from the project file):\n%sChoosing an entry sets both.", list.c_str());
        } else {
            tip("The sound the picture takes its hits from.",
                "response.low and response.onset (their envelopes and the onset's register) from this source.");
        }
    }
    next();
    changed |= feedCombo("Levels", feeds.levels, keys, false, engine, rows);
    tip("The sound the picture takes its loudness and bass from, read against its own loudness. Melody stays with the main mix.",
        "response.bass, level, levelSlow, intensity, sustain, transient and flux from this source, read "
        "against its own loudness. Melodic and pitch stay on the mix.");
    next();
    // ADR-1631: the audio history spectrum and onset fields hear (Resonator, the generative fields).
    const bool historyCustom = feeds.historySpectrum.has_value() || feeds.historyOnsets.has_value();
    if (feedCombo("History", feeds.history, keys, historyCustom, engine, rows)) {
        feeds.historySpectrum.reset();
        feeds.historyOnsets.reset();
        changed = true;
    }
    if (ImGui::IsItemHovered()) {
        if (historyCustom) {
            tooltip("Spectrum: %s\nOnsets: %s\n(from the project file). Choosing an entry sets both.",
                    feeds.spectrumSource().empty() ? "main mix" : display(feeds.spectrumSource()).c_str(),
                    feeds.onsetsSource().empty() ? "main mix" : display(feeds.onsetsSource()).c_str());
        } else {
            tip("The sound drawn by pictures that show the last few seconds.",
                "What spectrum and onset fields hear (Resonator, the generative fields). Each onset "
                "lands on the row of its register: low, mid or high. The beat stays the mix's.");
        }
    }
    if (changed) {
        engine.setFeeds(std::move(feeds));
    }
}

} // namespace

void drawFeedsRow(app::Engine& engine) { drawFeeds(engine, false); }
void drawFeedRows(app::Engine& engine) { drawFeeds(engine, true); }
bool feedsOffered(const app::Engine& engine) { return !feedKeys(engine).empty() || !engine.feeds().empty(); }

bool roleCombo(const char* label, audio::SourceRole& role) {
    bool changed = false;
    const bool wordless = std::string_view(label).starts_with("##");
    if (wordless ? kit::beginCombo(label, audio::sourceRoleName(role)) : ImGui::BeginCombo(label, audio::sourceRoleName(role))) {
        for (std::size_t i = 0; i < audio::kSourceRoleCount; ++i) {
            const auto r = static_cast<audio::SourceRole>(i);
            if (ImGui::Selectable(audio::sourceRoleName(r), r == role)) {
                changed = r != role;
                role = r;
            }
        }
        ImGui::EndCombo();
    }
    return changed;
}

} // namespace avgen::ui
