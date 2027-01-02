#include "app/settings.hpp"

#include "core/log.hpp"

#include <algorithm>
#include <fstream>
#include <system_error>
#include <cstdint>

namespace avgen::app {

using nlohmann::json;

const char* appearanceThemeName(AppearanceTheme theme) {
    switch (theme) {
    case AppearanceTheme::System: return "System";
    case AppearanceTheme::Dark: return "Dark";
    case AppearanceTheme::Light: return "Light";
    }
    return "System";
}

const char* projectionScalingName(ProjectionScaling scaling) {
    switch (scaling) {
    case ProjectionScaling::Fit: return "fit";
    case ProjectionScaling::Fill: return "fill";
    case ProjectionScaling::Stretch: return "stretch";
    }
    return "fit";
}

bool projectionScalingFromName(const std::string& name, ProjectionScaling& out) {
    for (const auto s : {ProjectionScaling::Fit, ProjectionScaling::Fill, ProjectionScaling::Stretch}) {
        if (name == projectionScalingName(s)) {
            out = s;
            return true;
        }
    }
    return false;
}

bool appearanceThemeFromName(const std::string& name, AppearanceTheme& out) {
    for (const auto theme : {AppearanceTheme::System, AppearanceTheme::Dark, AppearanceTheme::Light}) {
        if (name == appearanceThemeName(theme)) {
            out = theme;
            return true;
        }
    }
    return false;
}

json AppSettings::toJson() const {
    json doc;
    doc["format"] = kFormatName;
    doc["version"] = kFormatVersion;
    doc["general"] = json{{"canvasRenderScale", canvasRenderScale},
                          {"liveQuality", liveQualityPinned ? std::string(liveQualityLevelToken(*liveQualityPinned))
                                                            : std::string("auto")},
                          {"liveTargetFps", liveTargetFps},
                          {"liveFrameCap", liveFrameCap},
                          {"adaptiveCanvasFloor", adaptiveCanvasFloor},
                          {"liveAntialias", liveAntialias ? "fxaa" : "off"},
                          {"appearance", appearanceThemeName(appearance)},
                          {"renderFramePreview", renderFramePreview},
                          {"viewportCleanView", viewportCleanView},
                          {"clipSound", clipSound},
                          {"reviewViewMode", reviewViewMode},
                          {"timelineDensity", timelineDensity},
                          {"suspendViewportDuringRender", suspendViewportDuringRender}};
    doc["outputPreview"] = json{
        {"mode", ui::previewViewModeName(preview.mode)},
        {"outside", ui::outsideFrameName(preview.outside)},
        {"quality", ui::previewQualityName(preview.quality)},
        {"zoomFit", preview.zoom.fit},
        {"zoomScale", preview.zoom.scale},
        {"safeAreas", preview.guides.safeAreas},
        {"thirds", preview.guides.thirds},
        {"centreCross", preview.guides.centreCross},
        {"frameBorder", preview.guides.frameBorder},
        {"actionSafe", preview.guides.safe.actionFraction},
        {"titleSafe", preview.guides.safe.titleFraction},
        {"toolbar", preview.toolbar},
    };
    doc["studio"] = json{{"manualOnly", studio.manualOnly},
                         {"autosave", studio.autosave},
                         {"autosaveMinutes", studio.autosaveMinutes},
                         {"cleanup", studio.cleanup},
                         {"cleanupKeep", cleanup::levelName(studio.cleanupKeep)},
                         {"videosFolder", studio.videosFolder},
                         {"lastVersion", studio.lastVersion}};
    doc["updates"] = json{{"automatic", studio.updates.automatic},
                          {"lastCheck", studio.updates.lastCheck},
                          {"noticed", studio.updates.noticed},
                          {"reopen", studio.updates.reopen},
                          {"reopenFor", studio.updates.reopenFor}};
    doc["live"] = json{{"audioInput", live.audioInput}, {"midiInput", live.midiInput}, {"smoothing", live.smoothing}};
    if (!live.midiDisabled.empty()) {
        doc["live"]["midiDisabled"] = live.midiDisabled; // ADR-1704
    }
    if (!live.midiClockDevice.empty()) {
        doc["live"]["midiClockDevice"] = live.midiClockDevice; // ADR-3359
    }
    if (!live.setList.empty()) {
        doc["live"]["setList"] = live.setList; // ADR-2425
    }
    if (!live.warmed.empty()) {
        json warmed = json::array();
        for (const auto& w : live.warmed) {
            warmed.push_back(json{{"file", w.file}, {"project", w.project}, {"exe", w.exe}});
        }
        doc["live"]["warmed"] = std::move(warmed);
    }
    if (!live.lastRung.empty()) {
        json rungs = json::object();
        for (const auto& [file, rung] : live.lastRung) {
            rungs[file] = liveQualityLevelToken(static_cast<LiveQualityLevel>(std::min(rung, kLiveQualityLevels - 1)));
        }
        doc["live"]["lastRung"] = std::move(rungs); // ADR-3062
    }
    if (!live.reactsToInput.empty()) {
        json reacts = json::object();
        for (const auto& [file, input] : live.reactsToInput) {
            reacts[file] = input ? "input" : "song";
        }
        doc["live"]["reactTo"] = std::move(reacts); // ADR-3444
    }
    if (!live.inputSources.empty()) {
        json devices = json::object();
        for (const auto& [device, sources] : live.inputSources) {
            json list = json::array();
            for (const audio::InputSource& s : sources) {
                json item{{"key", s.key}, {"label", s.label}, {"channel", s.channel + 1}};
                if (s.pair) item["pair"] = true;
                if (s.role != audio::SourceRole::Other) item["role"] = audio::sourceRoleName(s.role); // ADR-1630
                if (s.gainDb != 0.0f) item["gainDb"] = s.gainDb;
                list.push_back(std::move(item));
            }
            devices[device] = std::move(list);
        }
        doc["live"]["inputSources"] = std::move(devices);
    }
    if (!live.inputMain.empty()) {
        json devices = json::object();
        for (const auto& [device, channels] : live.inputMain) {
            json list = json::array();
            for (const std::uint32_t c : channels) {
                list.push_back(c + 1);
            }
            devices[device] = std::move(list);
        }
        doc["live"]["inputMain"] = std::move(devices);
    }
    {
        json pj{{"display", projection.display},
                {"windowWidth", projection.windowWidth},
                {"windowHeight", projection.windowHeight},
                {"scaling", projectionScalingName(projection.scaling)},
                {"showLogo", projection.showLogo}};
        if (projection.fullscreen.has_value()) {
            pj["fullscreen"] = *projection.fullscreen;
        }
        doc["projection"] = std::move(pj);
    }
    doc["claude"] = claude.toJson();
    if (!assistant.empty()) {
        doc["assistant"] = assistant;
    }
    if (gemini != gemini::GeminiSettings{}) {
        doc["gemini"] = gemini.toJson();
    }
    return doc;
}

Result<AppSettings> AppSettings::fromJson(const json& doc) {
    if (!doc.is_object()) {
        return fail("settings must be a JSON object");
    }
    if (doc.value("format", std::string{}) != kFormatName) {
        return fail("not an avgen settings document");
    }
    const int version = doc.value("version", 0);
    if (version > kFormatVersion) {
        return fail("settings version {} is newer than this build understands ({})", version,
                    kFormatVersion);
    }
    AppSettings out;
    if (const auto general = doc.find("general"); general != doc.end() && general->is_object()) {
        out.canvasRenderScale = std::clamp(general->value("canvasRenderScale", 1.0f), 0.25f, 2.0f);
        // ADR-1083: "auto" or a level's token. Anything else is refused rather than guessed at.
        if (const auto quality = general->find("liveQuality"); quality != general->end()) {
            const std::string name = quality->is_string() ? quality->get<std::string>() : std::string{};
            if (name == "auto") {
                out.liveQualityPinned.reset();
            } else if (const auto level = liveQualityLevelFromToken(name)) {
                out.liveQualityPinned = *level;
            } else {
                return fail("general.liveQuality must be \"auto\", \"ultra\", \"high\", \"medium\", \"low\" or "
                            "\"emergency\"");
            }
        }
        // ADR-1080. Clamped rather than refused, like the scale: a hand-edited 1000 fps is "as fast as
        // it can", not a reason to lose the rest of the file.
        out.liveTargetFps =
            std::clamp(general->value("liveTargetFps", out.liveTargetFps), kLiveTargetFpsMin, kLiveTargetFpsMax);
        // ADR-1107. Not a bool is not a reason to lose the rest of the file: the default stands.
        if (const auto cap = general->find("liveFrameCap"); cap != general->end() && cap->is_boolean()) {
            out.liveFrameCap = cap->get<bool>();
        }
        // Clamped into the ladder's range (ADR-1024, ADR-1083).
        out.adaptiveCanvasFloor =
            std::clamp(general->value("adaptiveCanvasFloor", out.adaptiveCanvasFloor), kLiveScaleFloorMin, 1.0f);
        if (const auto aa = general->find("liveAntialias"); aa != general->end()) {
            const std::string name = aa->is_string() ? aa->get<std::string>() : std::string{};
            if (name != "fxaa" && name != "off") {
                return fail("general.liveAntialias must be \"fxaa\" or \"off\"");
            }
            out.liveAntialias = name == "fxaa";
        }
        out.renderFramePreview = general->value("renderFramePreview", out.renderFramePreview);
        out.viewportCleanView = general->value("viewportCleanView", out.viewportCleanView);
        out.clipSound = general->value("clipSound", out.clipSound);
        out.reviewViewMode = general->value("reviewViewMode", out.reviewViewMode);
        if (const auto d = general->find("timelineDensity"); d != general->end()) {
            const std::string name = d->is_string() ? d->get<std::string>() : std::string{};
            if (name != "compact" && name != "normal" && name != "expanded") {
                return fail("general.timelineDensity must be \"compact\", \"normal\" or \"expanded\"");
            }
            out.timelineDensity = name;
        }
        out.suspendViewportDuringRender =
            general->value("suspendViewportDuringRender", out.suspendViewportDuringRender);
        if (const auto appearance = general->find("appearance"); appearance != general->end()) {
            if (!appearance->is_string() || !appearanceThemeFromName(appearance->get<std::string>(), out.appearance)) {
                return fail("general.appearance must be System, Dark or Light");
            }
        }
    }
    // ADR-2276. A wrong type keeps the default rather than losing the rest of the file.
    if (const auto st = doc.find("studio"); st != doc.end() && st->is_object()) {
        // ADR-2660: `projectsLocation` (the old default folder for new projects) is ignored, not an error.
        if (const auto manual = st->find("manualOnly"); manual != st->end() && manual->is_boolean()) {
            out.studio.manualOnly = manual->get<bool>();
        }
        if (const auto on = st->find("autosave"); on != st->end() && on->is_boolean()) {
            out.studio.autosave = on->get<bool>();
        }
        if (const auto minutes = st->find("autosaveMinutes"); minutes != st->end() && minutes->is_number_integer()) {
            out.studio.autosaveMinutes = std::clamp(minutes->get<int>(), 1, 60);
        }
        if (const auto on = st->find("cleanup"); on != st->end() && on->is_boolean()) {
            out.studio.cleanup = on->get<bool>();
        }
        if (const auto keep = st->find("cleanupKeep"); keep != st->end() && keep->is_string()) {
            // A word this build does not know keeps the most, not the default: nothing goes that was asked to stay.
            out.studio.cleanupKeep = cleanup::levelFromName(keep->get<std::string>()).value_or(cleanup::Level::More);
        }
        if (const auto videos = st->find("videosFolder"); videos != st->end() && videos->is_string() &&
                                                          std::filesystem::path(videos->get<std::string>()).is_absolute()) {
            out.studio.videosFolder = videos->get<std::string>();
        }
        if (const auto last = st->find("lastVersion"); last != st->end() && last->is_string()) {
            out.studio.lastVersion = last->get<std::string>();
        }
    }
    if (const auto up = doc.find("updates"); up != doc.end() && up->is_object()) { // ADR-3417
        updates::Memory& m = out.studio.updates;
        if (const auto on = up->find("automatic"); on != up->end() && on->is_boolean()) {
            m.automatic = on->get<bool>();
        }
        if (const auto at = up->find("lastCheck"); at != up->end() && at->is_number_integer()) {
            m.lastCheck = std::max<std::int64_t>(0, at->get<std::int64_t>());
        }
        if (const auto said = up->find("noticed"); said != up->end() && said->is_string()) {
            m.noticed = said->get<std::string>();
        }
        if (const auto open = up->find("reopen"); open != up->end() && open->is_string()) {
            m.reopen = open->get<std::string>();
        }
        if (const auto by = up->find("reopenFor"); by != up->end() && by->is_string()) {
            m.reopenFor = by->get<std::string>();
        }
    }
    if (const auto lv = doc.find("live"); lv != doc.end() && lv->is_object()) {
        out.live.audioInput = lv->value("audioInput", out.live.audioInput);
        out.live.midiInput = lv->value("midiInput", out.live.midiInput);
        if (out.live.midiInput.empty()) {
            out.live.midiInput = "*";
        }
        out.live.smoothing = std::clamp(lv->value("smoothing", out.live.smoothing), 0.25f, 4.0f);
        out.live.midiClockDevice = lv->value("midiClockDevice", out.live.midiClockDevice); // ADR-3359
        if (const auto off = lv->find("midiDisabled"); off != lv->end() && off->is_array()) { // ADR-1704
            for (const auto& id : *off) {
                if (id.is_string()) {
                    out.live.midiDisabled.push_back(id.get<std::string>());
                }
            }
        }
        if (const auto list = lv->find("setList"); list != lv->end() && list->is_array()) { // ADR-2425
            for (const auto& path : *list) {
                if (path.is_string() && !path.get<std::string>().empty()) {
                    out.live.setList.push_back(path.get<std::string>());
                }
            }
        }
        if (const auto warmed = lv->find("warmed"); warmed != lv->end() && warmed->is_array()) {
            for (const auto& w : *warmed) {
                if (w.is_object() && w.contains("file") && w["file"].is_string()) {
                    out.live.warmed.push_back({w["file"].get<std::string>(), w.value("project", std::int64_t{0}),
                                               w.value("exe", std::int64_t{0})});
                }
            }
        }
        if (const auto rungs = lv->find("lastRung"); rungs != lv->end() && rungs->is_object()) { // ADR-3062
            for (const auto& [file, level] : rungs->items()) {
                if (level.is_string()) {
                    if (const auto l = liveQualityLevelFromToken(level.get<std::string>())) {
                        out.live.lastRung[file] = static_cast<std::size_t>(*l);
                    }
                }
            }
        }
        if (const auto reacts = lv->find("reactTo"); reacts != lv->end() && reacts->is_object()) { // ADR-3444
            for (const auto& [file, to] : reacts->items()) {
                if (to.is_string()) {
                    out.live.reactsToInput[file] = to.get<std::string>() == "input";
                }
            }
        }
        if (const auto devices = lv->find("inputSources"); devices != lv->end() && devices->is_object()) {
            for (const auto& [device, list] : devices->items()) {
                if (!list.is_array()) {
                    continue;
                }
                std::vector<audio::InputSource> sources;
                for (const auto& item : list) {
                    const int channel = item.is_object() ? item.value("channel", 0) : 0;
                    if (channel < 1) {
                        continue; // lenient like the rest of `live`: a bad row is dropped, not the file
                    }
                    // ADR-1630: the role, explicit only (an unknown one or none is `other`; `hits` is gone and not
                    // read).
                    const auto role = audio::sourceRoleFromName(item.value("role", std::string{}));
                    sources.push_back({.key = item.value("key", std::string{}),
                                       .label = item.value("label", std::string{}),
                                       .channel = static_cast<std::uint32_t>(channel - 1),
                                       .pair = item.value("pair", false),
                                       .role = role.value_or(audio::SourceRole::Other),
                                       .gainDb = std::clamp(item.value("gainDb", 0.0f), -24.0f, 24.0f)});
                }
                out.live.inputSources[device] = std::move(sources);
            }
        }
        if (const auto devices = lv->find("inputMain"); devices != lv->end() && devices->is_object()) {
            for (const auto& [device, list] : devices->items()) {
                std::vector<std::uint32_t> channels;
                if (list.is_array()) {
                    for (const auto& c : list) {
                        if (c.is_number_integer() && c.get<int>() >= 1) {
                            channels.push_back(static_cast<std::uint32_t>(c.get<int>() - 1));
                        }
                    }
                }
                if (!channels.empty()) {
                    out.live.inputMain[device] = std::move(channels);
                }
            }
        }
    }
    if (const auto pj = doc.find("projection"); pj != doc.end() && pj->is_object()) {
        // Lenient like `live`: a projector preference is never worth refusing the settings file over.
        out.projection.display = pj->value("display", out.projection.display);
        if (const auto logo = pj->find("showLogo"); logo != pj->end() && logo->is_boolean()) {
            out.projection.showLogo = logo->get<bool>();
        }
        if (const auto fs = pj->find("fullscreen"); fs != pj->end() && fs->is_boolean()) {
            out.projection.fullscreen = fs->get<bool>();
        }
        const auto size = [&](const char* key) -> std::uint32_t {
            const auto it = pj->find(key);
            if (it == pj->end() || !it->is_number()) {
                return 0;
            }
            const double v = it->get<double>();
            return v >= 16.0 && v <= 16384.0 ? static_cast<std::uint32_t>(v) : 0;
        };
        out.projection.windowWidth = size("windowWidth");
        out.projection.windowHeight = size("windowHeight");
        if (out.projection.windowWidth == 0 || out.projection.windowHeight == 0) {
            out.projection.windowWidth = out.projection.windowHeight = 0;
        }
        if (const auto sc = pj->find("scaling"); sc != pj->end() && sc->is_string()) {
            static_cast<void>(projectionScalingFromName(sc->get<std::string>(), out.projection.scaling));
        }
    }
    if (const auto pv = doc.find("outputPreview"); pv != doc.end() && pv->is_object()) {
        // A name this build does not know is a hard failure rather than a silent fall back to the
        // default. The whole point of the view mode is that the editor is in a state the person put
        // it in; quietly opening in Workspace because a newer build wrote "outputStereo" would be
        // the same class of defect ADR-225 exists about, one step removed.
        if (const auto it = pv->find("mode"); it != pv->end()) {
            if (!it->is_string() || !ui::previewViewModeFromName(it->get<std::string>(), out.preview.mode)) {
                return fail("outputPreview.mode is not a view mode this build knows");
            }
        }
        if (const auto it = pv->find("outside"); it != pv->end()) {
            if (!it->is_string() || !ui::outsideFrameFromName(it->get<std::string>(), out.preview.outside)) {
                return fail("outputPreview.outside must be show, dim or hide");
            }
        }
        if (const auto it = pv->find("quality"); it != pv->end()) {
            if (!it->is_string() ||
                !ui::previewQualityFromName(it->get<std::string>(), out.preview.quality)) {
                return fail("outputPreview.quality must be half, realtime or native");
            }
        }
        out.preview.zoom.fit = pv->value("zoomFit", out.preview.zoom.fit);
        out.preview.zoom.scale = pv->value("zoomScale", out.preview.zoom.scale);
        out.preview.guides.safeAreas = pv->value("safeAreas", out.preview.guides.safeAreas);
        out.preview.guides.thirds = pv->value("thirds", out.preview.guides.thirds);
        out.preview.guides.centreCross = pv->value("centreCross", out.preview.guides.centreCross);
        out.preview.guides.frameBorder = pv->value("frameBorder", out.preview.guides.frameBorder);
        out.preview.guides.safe.actionFraction =
            pv->value("actionSafe", out.preview.guides.safe.actionFraction);
        out.preview.guides.safe.titleFraction =
            pv->value("titleSafe", out.preview.guides.safe.titleFraction);
        out.preview.toolbar = pv->value("toolbar", out.preview.toolbar);
        // Refused rather than clamped. A title-safe area outside the action-safe area draws two
        // boxes in the wrong order and looks entirely plausible, which is precisely why a silent
        // repair here would be worse than a loud refusal.
        if (auto r = ui::validatePreviewViewState(out.preview); !r) {
            return fail("outputPreview: {}", r.error().message);
        }
    }
    if (const auto cl = doc.find("claude"); cl != doc.end()) {
        // ADR-2298. A hard failure: a settings file that carries a credential is told about, never quietly kept or
        // used.
        auto parsed = claude::ClaudeSettings::fromJson(*cl);
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        out.claude = std::move(*parsed);
    }
    if (const auto a = doc.find("assistant"); a != doc.end() && a->is_string()) {
        if (const std::string word = a->get<std::string>(); word == "claude" || word == "gemini") {
            out.assistant = word;
        }
    }
    if (const auto g = doc.find("gemini"); g != doc.end()) {
        out.gemini = gemini::GeminiSettings::fromJson(*g);
    }
    if (doc.contains("ai")) {
        // The provider settings before U-20. Nothing in them applies to Claude Code, and nothing is migrated.
        log::info("settings: the old 'ai' provider section is no longer read (the assistant runs Claude Code now)");
    }
    return out;
}

Result<void> AppSettings::save(const std::filesystem::path& path) const {
    if (path.empty()) {
        return {};
    }
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    // Beside-and-renamed: a crash mid-write must not leave a half-written file that reads as
    // corrupt settings on the next launch and loses the user's provider configuration.
    const std::filesystem::path temp = path.string() + ".tmp";
    {
        std::ofstream out(temp, std::ios::trunc);
        if (!out) {
            return fail("cannot write '{}'", temp.string());
        }
        out << toJson().dump(2) << '\n';
        if (!out) {
            return fail("failed writing '{}'", temp.string());
        }
    }
    std::filesystem::rename(temp, path, ec);
    if (ec) {
        std::filesystem::remove(temp, ec);
        return fail("cannot replace '{}': {}", path.string(), ec.message());
    }
    return {};
}

Result<AppSettings> AppSettings::load(const std::filesystem::path& path) {
    if (path.empty()) {
        return AppSettings{};
    }
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return AppSettings{}; // a first run, not a fault
    }
    std::ifstream in(path);
    if (!in) {
        return fail("cannot open '{}'", path.string());
    }
    json doc = json::parse(in, nullptr, false);
    if (doc.is_discarded()) {
        return fail("'{}' is not valid JSON", path.string());
    }
    return fromJson(doc);
}

std::filesystem::path AppSettings::pathIn(const std::filesystem::path& preferencesDir) {
    return preferencesDir.empty() ? std::filesystem::path{} : preferencesDir / "settings.json";
}

} // namespace avgen::app
