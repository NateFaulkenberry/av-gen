#include "ui/world_builder_panel.hpp"
#include "ui/world_edit.hpp"

#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/theme.hpp"
#include "app/engine.hpp"
#include "core/log.hpp"
#include "ui/style.hpp"

#include <SDL3/SDL_filesystem.h>
#include <fmt/format.h>
#include <imgui.h>

#include <algorithm>
#include <cstdio>
#include <ranges>

namespace avgen::ui {
namespace {

// mm:ss, or a dash. Elapsed times are always known; remaining ones frequently are not, and the
// whole point of the job system's honest ETA is undone by a UI that prints "0:00" for "no idea".
std::string clockText(double seconds) {
    if (!(seconds >= 0.0)) {
        return "--:--";
    }
    const int total = static_cast<int>(seconds);
    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "%d:%02d", total / 60, total % 60);
    return buffer;
}

const char* plural(std::size_t n) { return n == 1 ? "" : "s"; }

} // namespace

Result<assets::AssetLibrary> WorldBuilderPanel::resolveLibrary() const {
    if (!libraryPath_.empty()) {
        return assets::AssetLibrary::loadFile(libraryPath_);
    }
    return fail("no asset library found; set one in the World Builder");
}

void WorldBuilderPanel::draw(app::Engine& engine, app::JobSystem& jobs, app::WorldBuilder& builder) {
    // The library is found once and remembered. Scanning for it every frame would be file IO in
    // the UI loop for a value that changes when somebody says so.
    if (!librarySearched_) {
        librarySearched_ = true;
        for (const char* candidate : {"assets/manifest.json", "../assets/manifest.json",
                                      "../../assets/manifest.json"}) {
            if (std::filesystem::exists(candidate)) {
                libraryPath_ = std::filesystem::absolute(candidate).lexically_normal();
                break;
            }
        }
        // A downloaded app has its library beside it, whatever folder it was started from.
        // SDL's base path is the program's folder, or an app bundle's Resources.
        if (const char* base = SDL_GetBasePath(); libraryPath_.empty() && base != nullptr) {
            for (const char* candidate : {"assets/manifest.json", "../assets/manifest.json"}) {
                const auto beside = (std::filesystem::path(base) / candidate).lexically_normal();
                if (std::filesystem::exists(beside)) {
                    libraryPath_ = beside;
                    break;
                }
            }
        }
        if (auto lib = resolveLibrary()) {
            libraryCount_ = lib->size();
            libraryLabel_ = lib->license().empty() ? std::string("unknown licence") : lib->license();
            library_ = std::move(*lib);
        }
    }

    drawRecipe();

    const bool none = libraryCount_ == 0;
    const session::Gate gate = builder.busy() ? session::Gate{session::GateState::Disabled, "A world is being made.", {}}
                               : none         ? session::Gate{session::GateState::Disabled, "No asset library was found.", {}}
                                              : session::Gate::ok();
    if (kit::button("Generate world", {.kind = kit::ButtonKind::Primary}, gate)) {
        auto library = resolveLibrary();
        if (!library) {
            status_ = library.error().message;
            failed_ = true;
        } else {
            lastJob_ = builder.generate(recipe, std::move(*library));
            status_.clear();
            failed_ = false;
        }
    }
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    kit::fitText(none ? std::string("No asset library found") : fmt::format("{} asset{}, {}", libraryCount_, plural(libraryCount_), libraryLabel_),
                 none ? palette().warning : palette().textMuted);
    if (!none && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        ui::tooltip("%s", libraryPath_.string().c_str());
    }
    if (!status_.empty()) {
        kit::cardNote(failed_ ? kit::Tone::Bad : kit::Tone::Good, status_);
    }
    ImGui::Dummy(ImVec2(0.0f, 2.0f));

    drawWorldContents(engine);
    drawJobs(jobs);
}

void WorldBuilderPanel::drawRecipe() {
    if (kit::beginCard({.id = "Recipe", .title = "Recipe"})) {
        (void)kit::fieldRow("Name");
        char name[128];
        std::snprintf(name, sizeof(name), "%s", recipe.world.c_str());
        if (ImGui::InputText("##name", name, sizeof(name))) {
            recipe.world = name;
        }
        (void)kit::fieldRow("Seed", 90.0f);
        int seed = static_cast<int>(recipe.seed);
        if (ImGui::InputInt("##seed", &seed, 0, 0)) {
            recipe.seed = static_cast<std::uint32_t>(std::max(seed, 0));
        }
        ImGui::SameLine();
        if (kit::iconButton("another-seed", kit::icon::kAgain, "Another seed: the same recipe, laid out differently")) {
            recipe.seed = (recipe.seed * 1103515245U + 12345U) % 100000U;
        }
        kit::sliderRow("Size", &recipe.extent, 50.0f, 2000.0f, "%.0f m", "How far the world goes, side to side");
    }
    kit::endCard();
    if (kit::beginCard({.id = "Composition", .title = "Composition"})) {
        auto& c = recipe.composition;
        kit::sliderRow("Foreground", &c.foreground, 0.0f, 1.0f, "%.2f", "How dense the near ground is");
        kit::sliderRow("Midground", &c.midground, 0.0f, 1.0f);
        kit::sliderRow("Background", &c.background, 0.0f, 1.0f, "%.2f", "Silhouettes on the ridge line, seen from far away");
        kit::sliderRow("Empty space", &c.negativeSpace, 0.0f, 1.0f, "%.2f", "How much of the world is left empty");
        kit::sliderRow("Landmarks", &c.focalStrength, 0.0f, 1.0f, "%.2f", "How far the main subject outranks everything around it");
    }
    kit::endCard();
    if (kit::beginCard({.id = "What grows", .title = "What grows"})) {
        auto& e = recipe.ecology;
        for (const auto& [label, value] : {std::pair<const char*, float*>{"Flora", &e.flora}, {"Fungi", &e.fungi}, {"Rock", &e.rock},
                                           {"Crystal", &e.crystal}, {"Creatures", &e.creature}, {"Structures", &e.structure}}) {
            kit::sliderRow(label, value, 0.0f, 1.0f, "%.2f", "0: none at all");
        }
    }
    kit::endCard();
    auto& a = recipe.atmosphere;
    if (kit::beginCard({.id = "Atmosphere", .title = "Atmosphere", .state = {.text = fmt::format("Fog {:.2f}", a.fog)}, .startsOpen = false})) {
        kit::sliderRow("Fog", &a.fog, 0.0f, 1.0f);
        kit::sliderRow("Spores", &a.spores, 0.0f, 1.0f);
        kit::sliderRow("Floating", &a.floating, 0.0f, 1.0f);
        kit::sliderRow("Depth haze", &a.depthHaze, 0.0f, 1.0f);
    }
    kit::endCard();
    auto& l = recipe.lighting;
    if (kit::beginCard({.id = "Light", .title = "Light", .state = {.text = fmt::format("Key {:.2f}", l.key)}, .startsOpen = false})) {
        kit::sliderRow("Key", &l.key, 0.0f, 1.0f, "%.2f", "The moon or the sun");
        kit::sliderRow("Living light", &l.bioluminescence, 0.0f, 1.0f, "%.2f", "How much of the light the world itself gives");
        kit::sliderRow("Light in the air", &l.volumetric, 0.0f, 1.0f);
        kit::sliderRow("Bounce", &l.bounce, 0.0f, 1.0f);
    }
    kit::endCard();
}

void WorldBuilderPanel::drawWorldContents(app::Engine& engine) {
    if (!lastWorld) {
        return;
    }
    const app::GeneratedWorld& world = *lastWorld;
    const auto& plan = world.composed.plan;
    const std::size_t layers = world.composed.layers.size();
    if (kit::beginCard({.id = "Made", .title = "In this world", .state = {.text = fmt::format("{} layer{}", layers, plural(layers))}})) {
        // In the order the composer ranked them, which is the composition: what a camera director sorts by.
        bool first = true;
        for (const world::HeroPoint& hero : plan.heroes) {
            const bool placed = engine.params().find("nodes/" + hero.name + "/position") != nullptr;
            const kit::RowMark marks[] = {{.id = "Frame it", .glyph = kit::icon::kFrame, .tooltip = "Look at it"}};
            const std::string about = fmt::format("{:.0f} m tall. Cameras stay {:.0f} m away. It answers the music within {:.0f} m{}.", hero.height,
                                                  hero.preferredCameraDistance, hero.activationRadius,
                                                  hero.reactionProfile.empty() ? std::string() : ", as " + hero.reactionProfile);
            const std::string rank = placed ? fmt::format("{:.2f}", hero.importance) : std::string("Not placed");
            if (kit::listRow(hero.name.c_str(), {.name = hero.name, .detail = rank, .first = first, .tooltip = about.c_str(), .icon = kit::icon::kStar},
                             marks) == 0) {
                focusRequest = hero; // the viewport owns the camera: the panel only asks
            }
            first = false;
        }
        if (kit::cardPart("Zones", "Zones", {.text = std::to_string(plan.zones.size())})) {
            first = true;
            for (const world::EcologicalZone& zone : plan.zones) {
                std::string more;
                for (const auto& [category, scale] : zone.emphasis) {
                    more += fmt::format("{}{} x{:.2f}", more.empty() ? "" : ", ", category, scale);
                }
                kit::listRow(zone.name.c_str(), {.name = zone.name, .detail = fmt::format("{:.0f} m", zone.radius), .first = first,
                                                 .tooltip = more.empty() ? nullptr : more.c_str()});
                first = false;
            }
        }
        const world::ArtDirectionProfile& p = world.composed.profile;
        if (kit::cardPart("Art direction", "Art direction", {.text = p.name})) {
            kit::muted(p.description, true);
            kit::textRow("Glow", fmt::format("{:.3f} to {:.2f}", p.emission.silhouette, p.emission.brightest));
            kit::textRow("Key to fill", fmt::format("{:.1f} to {:.1f}, {:.1f}:1", p.lighting.keyIntensity, p.lighting.ambientIntensity, p.lighting.keyToAmbient()));
            (void)kit::fieldRow("Accent", 24.0f);
            ImGui::ColorButton("accent", ImVec4(p.heroAccent.r, p.heroAccent.g, p.heroAccent.b, 1.0f), 0, ImVec2(24.0f, 24.0f));
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            kit::muted(p.reserveAccent ? "Kept for the heroes" : "Used everywhere");
        }
    }
    kit::endCard();
}

void WorldBuilderPanel::drawJobs(app::JobSystem& jobs) {
    const auto statuses = jobs.statuses();
    const auto over = [](const app::JobStatus& j) { return app::jobStateIsTerminal(j.state); };
    const auto running = std::ranges::count_if(statuses, [&](const auto& j) { return !over(j); });
    if (kit::beginCard({.id = "Jobs", .title = "Jobs", .state = {.text = running == 0 ? std::string("None running") : fmt::format("{} running", running)}})) {
        bool first = true;
        for (const auto& job : statuses) {
            ImGui::PushID(static_cast<int>(job.id));
            const bool failed = job.state == app::JobState::Failed;
            std::string now = over(job) || job.state == app::JobState::Queued || job.state == app::JobState::Paused
                                  ? std::string(app::jobStateName(job.state))
                                  : (job.stageName.empty() ? job.currentOperation : job.stageName);
            now = now.empty() ? std::string(app::jobStateName(job.state)) : now;
            now[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(now[0])));
            if (!over(job) && job.stageCount > 1) {
                now += fmt::format(", {} of {}", job.stageIndex + 1, job.stageCount);
            }
            const kit::RowMark marks[] = {{.id = "Cancel", .glyph = kit::icon::kClose, .tooltip = "Cancel",
                                           .gate = !job.cancellable || over(job) ? session::Gate{session::GateState::Hidden, {}, {}} : session::Gate::ok()}};
            std::string log;
            for (const auto& line : job.logs) {
                log += (log.empty() ? "" : "\n") + line;
            }
            const std::string& about = failed && !job.error.empty() ? job.error : log.empty() ? job.currentOperation : log;
            if (kit::listRow("job", {.name = job.name, .detail = now, .first = first, .tooltip = about.empty() ? nullptr : about.c_str(),
                                     .tone = failed ? kit::Tone::Bad : kit::Tone::Plain}, marks) == 0) {
                static_cast<void>(jobs.cancel(job.id));
            }
            first = false;
            if (!over(job)) {
                // What is left is often not known, and then it is not said.
                const std::string time = job.estimatedRemainingSeconds >= 0.0 ? "-" + clockText(job.estimatedRemainingSeconds) : clockText(job.elapsedSeconds);
                if (job.progressKnown) {
                    ImGui::SetNextItemWidth(-1.0f);
                    kit::meter(job.progress, time);
                } else {
                    kit::busyGlyph();
                    ImGui::SameLine();
                    kit::monoText(time);
                }
            }
            if (failed && !job.error.empty()) {
                kit::cardNote(kit::Tone::Bad, job.error);
            }
            ImGui::PopID();
        }
        const session::Gate clear = static_cast<std::size_t>(running) == statuses.size() ? session::Gate{session::GateState::Disabled, "Nothing has finished.", {}}
                                                                                         : session::Gate::ok();
        if (!statuses.empty()) {
            ImGui::Dummy(ImVec2(0.0f, 2.0f));
        }
        if (kit::button("Clear finished", {}, clear)) {
            jobs.clearFinished();
        }
    }
    kit::endCard();
}

void WorldBuilderPanel::applyFinished(app::Engine& engine, app::WorldBuilder& builder, EditHistory& history) {
    if (engine.takeReplaying()) {
        return; // a take is playing: the worlds wait in the builder until the project is back
    }
    for (const auto& world : builder.collect()) {
        if (engine.composition() == nullptr) {
            engine.newComposition();
        }
        Result<void> installed;
        history.push(measuredEdit(engine, "Generate " + world.recipe.world, [&] { installed = app::installWorld(engine, world); }));
        if (!installed) {
            status_ = installed.error().message;
            failed_ = true;
            log::warn("world builder: {}", status_);
        } else {
            const std::size_t layers = world.composed.layers.size();
            status_ = fmt::format("{}: {} layer{} in {:.1f} s", world.recipe.world, layers, plural(layers), world.composeSeconds);
            failed_ = false;
            lastWorld = world;
        }
    }
}

} // namespace avgen::ui
