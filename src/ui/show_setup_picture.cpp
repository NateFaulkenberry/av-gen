// Show setup's cards for what goes out: the projection, more output windows, the shared picture and live quality (ADR-1026,
// ADR-1087, ADR-2426, ADR-3453). What comes in is in show_setup_sections.cpp.

#include "app/output_manager.hpp"
#include "app/projection.hpp"
#include "app/settings.hpp"
#include "platform/window.hpp"
#include "ui/control_panel.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/studio/perform_monitor.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/workspace/show_setup_logic.hpp"

#include <fmt/format.h>
#include <imgui.h>

#include <algorithm>
#include <array>
#include <string>
#include <vector>

namespace avgen::ui {

namespace {

using kit::Tone;

// Over the last item, on or off, once the pointer has settled.
void tip(const std::string& words) {
    if (!words.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayShort)) {
        tooltipUnformatted(words.c_str());
    }
}

// Several numbers on one row, in the figures' face.
bool dragRow(int count, const char* id, float* values, float speed, float low, float high) {
    const kit::MonoScope mono;
    return ImGui::DragScalarN(id, ImGuiDataType_Float, values, count, speed, &low, &high, "%.3f");
}

int percent(float share) { return static_cast<int>(share * 100.0f + 0.5f); }

// A short list as a combo. True when `index` changed.
template <std::size_t N>
bool choice(const char* id, int& index, const std::array<const char*, N>& names) {
    bool changed = false;
    if (kit::beginCombo(id, names[static_cast<std::size_t>(std::clamp(index, 0, static_cast<int>(N) - 1))])) {
        for (std::size_t i = 0; i < N; ++i) {
            if (ImGui::Selectable(names[i], static_cast<int>(i) == index) && static_cast<int>(i) != index) {
                index = static_cast<int>(i);
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    return changed;
}

std::string displayLabel(const platform::DisplayInfo& d) {
    return fmt::format("{}, {} x {}{}", d.name, d.width, d.height,
                       d.refreshRate > 0.0f ? fmt::format(", {:.0f} Hz", static_cast<double>(d.refreshRate)) : std::string());
}

// The connected displays by name; `display` is an index into them, -1 the default one. True when it changed.
bool displayCombo(const char* id, int& display, const std::vector<platform::DisplayInfo>& displays) {
    std::string shown = display < 0 ? std::string("Default display") : fmt::format("Display {}, not connected", display + 1);
    for (const auto& d : displays) {
        if (d.index == display) {
            shown = displayLabel(d);
        }
    }
    bool changed = false;
    if (kit::beginCombo(id, shown)) {
        for (const auto& d : displays) {
            ImGui::PushID(d.index);
            if (ImGui::Selectable(displayLabel(d).c_str(), d.index == display) && d.index != display) {
                display = d.index;
                changed = true;
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    return changed;
}

} // namespace

void ControlPanel::drawLiveProjection(bool locked) {
    app::AppSettings* machine = settings.settings;
    const std::string remembered = machine != nullptr ? machine->projection.display : std::string();
    const app::ProjectionDisplayChoice choiceNow = app::chooseProjectionDisplay(liveDisplays_, remembered);
    const bool missing = !remembered.empty() && choiceNow.fellBack;

    kit::Heading state{.text = "Off"};
    if (projection.active) {
        state = {.text = projection.display.empty() ? std::string("On") : "On " + projection.display, .dot = 1,
                 .tooltip = projection.status};
        if (projection.slow) {
            state.tone = Tone::Warning;
            state.dot = -1;
        }
    } else if (missing) {
        state = {.text = "Display not connected", .tone = Tone::Warning, .tooltip = remembered + " is not connected."};
    } else if (choiceNow.index >= 0 && !choiceNow.primary) {
        state.text = "Ready";
    }
    if (kit::beginCard({.id = "Projection", .title = "Projection", .state = state, .locked = locked}) && machine != nullptr) {
        auto& pj = machine->projection;
        bool changed = false;
        const auto label = [](const app::ProjectionDisplay& d) {
            return fmt::format("{}, {} x {}{}", d.name, d.width, d.height, d.primary ? ", this screen" : "");
        };
        const app::ProjectionDisplayChoice automatic = app::chooseProjectionDisplay(liveDisplays_, {});
        const std::string automaticLabel = automatic.name.empty() ? std::string("Automatic")
                                           : automatic.primary    ? std::string("Automatic, this screen")
                                                                  : "Automatic, " + automatic.name;
        std::string shown = pj.display.empty() ? automaticLabel : pj.display + ", not connected";
        for (const auto& d : liveDisplays_) {
            if (!pj.display.empty() && d.name == pj.display) {
                shown = label(d);
            }
        }
        kit::fieldRow("Display");
        if (kit::beginCombo("##projection-display", shown)) {
            if (ImGui::Selectable(automaticLabel.c_str(), pj.display.empty())) {
                pj.display.clear();
                pj.fullscreen.reset(); // automatic: full screen exactly when it is not this screen
                changed = true;
            }
            for (const auto& d : liveDisplays_) {
                ImGui::PushID(d.index);
                if (ImGui::Selectable(label(d).c_str(), d.name == pj.display)) {
                    pj.display = d.name;
                    pj.fullscreen = !d.primary; // a projector fills; this screen gets a window
                    changed = true;
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        tip("Automatic is the first display that is not this screen. The choice is remembered on this Mac, by name.");
        if (missing) {
            kit::cardNote(Tone::Warning, fmt::format("{} is not connected. The projection opens on {}.", pj.display,
                                                     choiceNow.name.empty() ? std::string("the default display") : choiceNow.name));
        }
        bool fullscreen = app::projectionFullscreen(pj, choiceNow);
        kit::fieldRow("Full screen");
        if (kit::check("##projection-fullscreen", &fullscreen)) {
            pj.fullscreen = fullscreen;
            changed = true;
        }
        {
            static constexpr std::array<const char*, 4> sizes{"Automatic", "1920 x 1080", "1280 x 720", "960 x 540"};
            static constexpr std::array<std::uint32_t, 4> widths{0, 1920, 1280, 960};
            static constexpr std::array<std::uint32_t, 4> heights{0, 1080, 720, 540};
            int size = 0;
            for (std::size_t i = 1; i < sizes.size(); ++i) {
                if (pj.windowWidth == widths[i] && pj.windowHeight == heights[i]) {
                    size = static_cast<int>(i);
                }
            }
            kit::fieldRow("Window size");
            ImGui::BeginDisabled(fullscreen);
            if (choice("##projection-size", size, sizes)) {
                pj.windowWidth = widths[static_cast<std::size_t>(size)];
                pj.windowHeight = heights[static_cast<std::size_t>(size)];
                changed = true;
            }
            ImGui::EndDisabled();
            tip(fullscreen ? "Full screen fills the display."
                           : "Automatic is the whole of another display, or half of this screen.");
        }
        {
            static constexpr std::array<const char*, 3> shapes{"Fit", "Fill", "Stretch"};
            int shape = static_cast<int>(pj.scaling);
            kit::fieldRow("Shape");
            if (choice("##projection-scaling", shape, shapes)) {
                pj.scaling = static_cast<app::ProjectionScaling>(shape);
                changed = true;
            }
            tip("When the screen is not the picture's shape. Fit shows the whole picture with black bars, Fill cuts its "
                "edges, Stretch distorts it.");
        }
        if (!projection.status.empty() && (projection.slow || !projection.active)) { // why it ended, or what is wrong
            kit::cardNote(projection.slow ? Tone::Warning : Tone::Muted, projection.status);
        }
        if (changed && onProjectionSettingsChanged) {
            onProjectionSettingsChanged();
        }
    }
    kit::endCard();
}

void ControlPanel::drawOutputs(bool locked) {
    std::size_t open = 0;
    std::size_t failed = 0;
    std::size_t listed = 0;
    if (outputs != nullptr) {
        for (const auto& out : outputs->outputs()) {
            if (!out->projection) { // the projection has its own card
                ++listed;
                open += out->open() ? 1 : 0;
                failed += out->lastError.empty() ? 0 : 1;
            }
        }
    }
    kit::Heading state{.text = "None"};
    if (failed > 0) {
        state = {.text = failed == 1 ? std::string("1 has a problem") : fmt::format("{} have a problem", failed),
                 .tone = Tone::Warning};
    } else if (open > 0) {
        state = {.text = fmt::format("{} open", open), .dot = 1};
    } else if (listed > 0) {
        state.text = fmt::format("{} closed", listed);
    }
    if (kit::beginCard({.id = "More outputs", .title = "More outputs", .state = state, .startsOpen = listed > 0, .locked = locked}) &&
        outputs != nullptr) {
        const std::vector<platform::DisplayInfo> displays = platform::Window::displays();
        if (!displays.empty() && std::none_of(displays.begin(), displays.end(),
                                              [&](const auto& d) { return d.index == newOutputDisplay_; })) {
            newOutputDisplay_ = displays.front().index;
        }
        kit::fieldRow("New output");
        displayCombo("##new-output-display", newOutputDisplay_, displays);
        kit::fieldRow("");
        kit::check("Full screen##new-output", &newOutputFullscreen_);
        ImGui::SameLine(0.0f, 12.0f);
        const session::Gate gate =
            displays.empty() ? session::Gate{session::GateState::Disabled, "No display is connected.", {}} : session::Gate::ok();
        if (kit::button("Add", {.tooltip = workspace::kStartsShow}, gate)) {
            app::OutputDesc desc;
            for (std::size_t n = listed + 1;; ++n) { // a name no output has, whatever was removed before
                desc.name = "output" + std::to_string(n);
                if (outputs->find(desc.name) == nullptr) {
                    break;
                }
            }
            desc.display = newOutputDisplay_;
            desc.fullscreen = newOutputFullscreen_;
            if (auto r = outputs->add(desc); !r) {
                outputProblem_ = r.error().message;
            } else {
                outputProblem_.clear();
                if (onOutputsChanged) {
                    onOutputsChanged();
                }
            }
        }
        if (!outputProblem_.empty()) {
            kit::cardNote(Tone::Warning, outputProblem_);
        }
        std::string removeName;
        bool changed = false;
        for (auto& out : outputs->outputs()) {
            if (!out->projection) {
                changed |= drawOutput(*out, displays, removeName);
            }
        }
        if (!removeName.empty()) {
            outputs->remove(removeName);
            changed = true;
        }
        if (changed && onOutputsChanged) {
            onOutputsChanged();
        }
    }
    kit::endCard();
}

// One output window: where it is, and its crop, corners, blending and colour. True when its window has to be opened again.
bool ControlPanel::drawOutput(app::Output& out, const std::vector<platform::DisplayInfo>& displays, std::string& removeName) {
    app::OutputDesc& d = out.desc;
    bool changed = false;
    ImGui::PushID(d.name.c_str());
    kit::Heading state{.text = out.open() ? "Open" : "Closed", .dot = out.open() ? 1 : 0,
                       .tooltip = fmt::format("{} frames shown", out.framesPresented)};
    if (!out.lastError.empty()) {
        state = {.text = "Problem", .tone = Tone::Warning, .tooltip = out.lastError};
    }
    const kit::RowMark close{.id = "##remove", .glyph = kit::icon::kClose, .tooltip = "Close and remove"};
    bool remove = false;
    const bool shown = kit::cardPart("output", d.name, state, true, &close, &remove);
    if (remove) {
        removeName = d.name;
    }
    if (shown) {
        if (!out.lastError.empty()) {
            kit::cardNote(Tone::Warning, out.lastError);
        }
        kit::fieldRow("On");
        changed |= kit::check("##enabled", &d.enabled);
        tip(workspace::kStartsShow);
        kit::fieldRow("Display");
        changed |= displayCombo("##display", d.display, displays);
        kit::fieldRow("Window");
        changed |= kit::check("Full screen", &d.fullscreen);
        ImGui::SameLine(0.0f, 12.0f);
        changed |= kit::check("Borderless", &d.borderless);
        ImGui::SameLine(0.0f, 12.0f);
        changed |= kit::check("On top", &d.alwaysOnTop);
        std::array<int, 2> size{static_cast<int>(d.width), static_cast<int>(d.height)};
        kit::fieldRow("Size", 144.0f);
        ImGui::BeginDisabled(d.fullscreen);
        {
            kit::MonoScope mono;
            if (ImGui::InputInt2("##size", size.data())) {
                d.width = static_cast<std::uint32_t>(std::clamp(size[0], 16, 16384));
                d.height = static_cast<std::uint32_t>(std::clamp(size[1], 16, 16384));
                changed = true;
            }
        }
        ImGui::EndDisabled();
        // Crop, corners, blending and colour apply at once: the window stays open.
        auto& m = d.mapping;
        if (kit::cardPart("mapping", "Crop, corners and blending", {.text = m.isIdentity() ? "As it comes" : "Changed"})) {
            std::array<float, 4> crop{m.crop.x, m.crop.y, m.crop.w, m.crop.h};
            kit::fieldRow("Crop");
            if (dragRow(4, "##crop", crop.data(), 0.002f, 0.0f, 1.0f)) {
                m.crop = {crop[0], crop[1], std::max(0.001f, crop[2]), std::max(0.001f, crop[3])};
            }
            tip("Left, top, width and height");
            static constexpr std::array<const char*, 4> corners{"Top left", "Top right", "Bottom right", "Bottom left"};
            for (std::size_t c = 0; c < corners.size(); ++c) {
                std::array<float, 2> xy{m.corners[c].x, m.corners[c].y};
                ImGui::PushID(static_cast<int>(c));
                kit::fieldRow(corners[c]);
                if (dragRow(2, "##corner", xy.data(), 0.002f, -0.5f, 1.5f)) {
                    m.corners[c] = {xy[0], xy[1]};
                }
                ImGui::PopID();
            }
            std::array<float, 4> blend{m.blend.left, m.blend.right, m.blend.top, m.blend.bottom};
            kit::fieldRow("Blend edges");
            if (dragRow(4, "##blend", blend.data(), 0.002f, 0.0f, 0.5f)) {
                m.blend = {blend[0], blend[1], blend[2], blend[3]};
            }
            tip("Left, right, top and bottom");
            kit::fieldRow("Blend gamma");
            kit::slider("##blend-gamma", &m.blendGamma, 0.1f, 5.0f, "%.2f");
            kit::fieldRow("Brightness");
            kit::slider("##brightness", &m.brightness, 0.0f, 4.0f, "%.2f");
            kit::fieldRow("Gamma");
            kit::slider("##gamma", &m.gamma, 0.2f, 4.0f, "%.2f");
            kit::fieldRow("Flip");
            kit::check("Across", &m.flipX);
            ImGui::SameLine(0.0f, 12.0f);
            kit::check("Down", &m.flipY);
            ImGui::SameLine(0.0f, 12.0f);
            if (kit::button("Reset", {.icon = kit::icon::kReset})) {
                m = rendering::OutputMapping::identity();
            }
        }
    }
    ImGui::PopID();
    return changed;
}

void ControlPanel::drawShare(bool locked) {
    kit::Heading state{.text = "Off"};
    if (shareOpen) {
        state = {.text = "On", .dot = 1, .tooltip = shareStatus};
    }
    if (shareFailed) {
        state = {.text = "Problem", .tone = Tone::Warning, .tooltip = shareStatus};
    }
    if (kit::beginCard({.id = "Share the picture", .title = "Share the picture", .state = state, .startsOpen = false, .locked = locked})) {
        static constexpr std::array<const char*, 3> names{"Off", "Syphon", "NDI"};
        static constexpr std::array<const char*, 3> kinds{"off", "syphon", "ndi"};
        kit::fieldRow("Send as");
        choice("##share-kind", shareKind_, names);
        if (!shareOpen && !shareFailed) { // which of them this Mac has
            tip(shareStatus);
        }
        const kit::ButtonLook apply{.tooltip = workspace::kStartsShow};
        kit::fieldRow("Name");
        ImGui::SetNextItemWidth(std::max(
            40.0f, ImGui::GetContentRegionAvail().x - kit::buttonSize("Apply", apply).x - kit::metrics().itemSpacingX));
        ImGui::InputText("##share-name", shareName_, sizeof(shareName_));
        ImGui::SameLine();
        if (kit::button("Apply", apply) && onShare) {
            onShare(kinds[static_cast<std::size_t>(shareKind_)], shareName_);
        }
        if (shareFailed) {
            kit::cardNote(Tone::Warning, shareStatus);
        } else if (shareOpen) {
            kit::textRow("Sending", shareStatus);
        }
    }
    kit::endCard();
}

namespace {

// Why the target is not held, in a sentence, or nothing.
std::string targetProblem(const ControlPanel::LiveQualityView& q) {
    if (q.cpuOverFrame) { // diagnosed, never acted on: no level of quality makes the CPU faster
        return fmt::format("The CPU alone takes {:.1f} ms, longer than a frame at {:.0f} fps. Lowering the quality does not "
                           "help.",
                           q.cpuMs, q.targetFps);
    }
    const std::string lowest = q.unsustainable ? q.minimumLevel : q.level;
    if (q.unsustainable || q.atBottomOver) {
        return q.paced ? fmt::format("Frames are still missed at the lowest quality ({}).", lowest)
                       : fmt::format("At the lowest quality ({}) a frame takes {:.1f} ms of the {:.1f} ms there is.", lowest,
                                     q.gpuMs, q.budgetMs);
    }
    return {};
}

} // namespace

void ControlPanel::drawLiveQuality(bool locked) {
    app::AppSettings* machine = settings.settings;
    const auto& q = liveQuality;
    const std::string problem = q.available ? targetProblem(q) : std::string();
    kit::Heading state;
    if (!problem.empty()) {
        state = {.text = "Target not held", .tone = Tone::Warning, .tooltip = problem};
    } else if (q.available) {
        state.text = fmt::format("{}, {:.0f} fps", q.level, q.targetFps);
    }
    if (kit::beginCard({.id = "Live quality", .title = "Live quality", .state = state, .locked = locked})) {
        if (!problem.empty()) {
            kit::cardNote(Tone::Warning, problem);
        }
        if (q.available && machine != nullptr) {
            drawQualityChoices(*machine);
        }
        if (q.available) {
            drawQualityNow();
        }
        if (kit::cardPart("limits", "Limits and details")) {
            drawQualityLimits(machine);
        }
    }
    kit::endCard();
}

void ControlPanel::drawQualityChoices(app::AppSettings& machine) {
    const auto& q = liveQuality;
    const auto changed = [this] {
        if (onLiveQualityChanged) {
            onLiveQualityChanged();
        }
    };
    // The choice and its order are Perform's monitor's too (ui/studio/perform_monitor.hpp).
    const std::size_t now = studio::rungChoiceIndex(machine.liveQualityPinned);
    kit::fieldRow("Quality");
    ImGui::BeginDisabled(q.qualityFromCommandLine);
    if (kit::beginCombo("##quality", studio::rungChoiceLabel(now))) {
        for (std::size_t i = 0; i < studio::kRungChoices; ++i) {
            if (ImGui::Selectable(studio::rungChoiceLabel(i), i == now)) {
                machine.liveQualityPinned = studio::rungFromChoice(i);
                changed();
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    tip(q.qualityFromCommandLine ? "Set for this run when AV Gen was started."
                                 : "Auto lowers the quality step by step when the target is not held, and raises it again "
                                   "when it is. The others stay where they are. A render is never affected.");
    kit::fieldRow("Target", 96.0f);
    ImGui::BeginDisabled(q.targetFromCommandLine);
    if (kit::beginCombo("##target", fmt::format("{} fps", machine.liveTargetFps))) {
        for (const int fps : app::kLiveTargetChoices) {
            if (ImGui::Selectable(fmt::format("{} fps", fps).c_str(), fps == machine.liveTargetFps)) {
                machine.liveTargetFps = fps;
                changed();
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    tip(q.targetFromCommandLine ? "Set for this run when AV Gen was started."
                                : "The frame rate the live picture is held to, whatever the screen's own rate is.");
    // ADR-1107: beside Target, because it is about how the target is held.
    ImGui::SameLine(0.0f, 12.0f);
    if (kit::check("Cap at target", &machine.liveFrameCap) && settings.onChanged) {
        settings.onChanged();
    }
    tip("Shows frames evenly at the target rate, which looks smoother than as many as the graphics card can make. Off: as "
        "fast as possible. A render is never affected.");
}

void ControlPanel::drawQualityNow() {
    const auto& q = liveQuality;
    kit::textRow("Picture now", fmt::format("{}, {} x {}", q.level, q.internalWidth, q.internalHeight));
    tip(fmt::format("Shown at {} x {}.\n{}{} changes this session{}.", q.outputWidth, q.outputHeight,
                    q.automatic ? "Chosen by Auto. " : "", q.transitions,
                    q.reverts > 0 ? fmt::format(", {} of them raised and lowered again", q.reverts) : std::string()));
    // ADR-1362: capped, the GPU slows into the idle part of the frame, so its time is shown but not flagged; the frames
    // that were late are what Auto goes by.
    const bool over = !q.paced && q.gpuMs > q.budgetMs;
    kit::fieldRow("GPU");
    kit::meter(q.gpuMs >= 0.0 && q.budgetMs > 0.0 ? static_cast<float>(q.gpuMs / q.budgetMs) : 0.0f,
               q.gpuMs >= 0.0 ? fmt::format("{:.1f} ms", q.gpuMs) : std::string("-"), over ? palette().warning : 0);
    tip(fmt::format("{:.1f} ms is there for each frame.{}", q.budgetMs,
                    q.paced ? " Capped at the target, the graphics card takes its time, so this reads close to full." : ""));
    if (q.paced) {
        kit::textRow("Missed", q.recentMisses <= 0   ? std::string("No frames")
                               : q.recentMisses == 1 ? std::string("1 frame")
                                                     : fmt::format("{} frames", q.recentMisses),
                     q.recentMisses > 0 ? Tone::Warning : Tone::Plain);
        tip("Frames that came late in the last few seconds.");
    }
}

void ControlPanel::drawQualityLimits(app::AppSettings* machine) {
    const auto& q = liveQuality;
    if (q.available) {
        static constexpr std::array<const char*, 3> profiles{"Quality", "Balanced", "Performance"};
        int profile = q.profile == "BALANCED" ? 1 : q.profile == "PERFORMANCE" ? 2 : 0;
        kit::fieldRow("Profile");
        if (choice("##profile", profile, profiles) && onSetLiveProfile) {
            onSetLiveProfile(profile);
        }
        tip("The most the live picture may use, saved with the project.\nQuality: the picture as it is set.\nBalanced: small and "
            "far things cast no shadows, far particles stop, fog is at most half resolution.\nPerformance: also 85% "
            "resolution, quarter-resolution fog, two shadow steps, half the motion blur and depth of field, fewer particles "
            "and coarser detail sooner.\nHeroes are never reduced.");
        static constexpr std::array<const char*, 5> levels{"Ultra", "High", "Medium", "Low", "Emergency"};
        int lowest = 4;
        for (std::size_t k = 0; k < levels.size(); ++k) {
            lowest = q.minimumLevel == levels[k] ? static_cast<int>(k) : lowest;
        }
        kit::fieldRow("Lowest");
        if (choice("##lowest", lowest, levels) && onSetLiveMinimum) {
            onSetLiveMinimum(lowest);
        }
        tip("The lowest quality Auto may go to, saved with the project.");
    }
    if (machine != nullptr) {
        static constexpr std::array<const char*, 2> modes{"Off", "FXAA"};
        int mode = machine->liveAntialias ? 1 : 0;
        kit::fieldRow("Anti-aliasing");
        if (choice("##antialiasing", mode, modes)) {
            machine->liveAntialias = mode == 1;
            if (settings.onChanged) {
                settings.onChanged();
            }
        }
        tip("Smooths the edges of the live picture. It is the same setting as in Settings, Live picture.");
    }
    if (!q.available) {
        return;
    }
    const auto& s = q.quality;
    kit::textRow("CPU", q.cpuMs >= 0.0 ? fmt::format("{:.1f} ms", q.cpuMs) : std::string("Not measured yet"));
    kit::textRow("Last drop", q.lastDrop.empty() ? std::string("None") : q.lastDrop, // ADR-1600
                 q.lastDrop.empty() ? Tone::Muted : Tone::Plain);
    if (!q.lastDrop.empty()) {
        tip(fmt::format("{}\n{} this session.", q.lastDrop, q.drops));
    }
    const std::string usual = q.strategy == "resolution first" ? "Resolution" : q.strategy == "effects first" ? "Effects" : "A little of each";
    kit::textRow("Gives up first", q.priority.empty() ? usual : q.priority);
    tip(q.strategyStated || !q.priority.empty() ? "Chosen by this project." : "The usual order. A project can choose its own.");
    if (!q.overrides.empty()) {
        kit::textRow("Project limits", q.overrides);
    }
    kit::textRow("Resolution", fmt::format("{}%", percent(s.renderScale)));
    kit::textRow("Fog", fmt::format("{}% resolution, {}% steps", percent(s.volumeResolutionScale), percent(s.volumeStepScale)));
    kit::textRow("Shadows", fmt::format("{} steps, {} px, {}", s.cascadeCount, s.shadowResolution, s.softShadows ? "soft" : "plain"));
    tip(fmt::format("Things smaller than {:.0f} px cast none. Shadows of sculpted shapes are at {} size.",
                    static_cast<double>(s.shadowCasterMinPixels),
                    s.sdfShadowScale <= 1 ? "full" : s.sdfShadowScale == 2 ? "half" : "a quarter")); // ADR-1165
    kit::textRow("Motion blur", s.motionBlur ? fmt::format("On, {}% samples", percent(s.postEffectQuality)) : std::string("Off"));
    kit::textRow("Depth of field", s.depthOfField ? fmt::format("On, {}% samples", percent(s.postEffectQuality)) : std::string("Off"));
    kit::textRow("Draw distance", fmt::format("{}%, detail {:+.2f}", percent(s.drawDistanceScale), static_cast<double>(s.lodBias)));
    kit::textRow("Particles", fmt::format("{}%, {}", percent(s.particleSpawnScale),
                                          s.particleCullDistance > 0.0f
                                              ? fmt::format("none past {:.0f} m", static_cast<double>(s.particleCullDistance))
                                              : std::string("far ones kept")));
    if (onSaveLiveProfile) {
        if (kit::button("Save live profile")) {
            onSaveLiveProfile();
        }
        tip("Saves the target, the profile, the lowest quality and what gives way first in the project.");
    }
}

} // namespace avgen::ui
