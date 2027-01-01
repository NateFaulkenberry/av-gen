// The Performance panel (ControlPanel's): how long frames take, where the time goes, what is in the picture, parts of it
// switched off to see what they cost, and the review of what would make it faster (ADR-1100/1101).
//
// What it shows is a stretch of time rather than this frame, because one frame's time says very little. None of it is a
// measurement to quote: the editor draws on the same GPU (ADR-170).

#include "ui/control_panel.hpp"

#include "app/engine.hpp"
#include "ui/help_panel.hpp"
#include "ui/kit/controls.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/plot_look.hpp"
#include "ui/kit/property_row_logic.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <implot.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cstdio>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace avgen::ui {

namespace {

std::string ms(double v) { return v < 0.0 ? std::string("Not known") : fmt::format("{:.{}f} ms", v, v < 10.0 ? 2 : 1); }
std::string mb(double bytes) { return fmt::format("{:.1f} MB", bytes / (1024.0 * 1024.0)); }

std::string count(double n) {
    return n >= 1.0e6 ? fmt::format("{:.2f} million", n / 1.0e6) : n >= 1.0e4 ? fmt::format("{:.0f} thousand", n / 1.0e3) : fmt::format("{:.0f}", n);
}

// A number large enough to read at a glance, and what it is under it.
void tile(float width, const std::string& number, const char* words, const std::string& tip, kit::Tone tone = kit::Tone::Plain) {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const ImVec2 size(width, 56.0f);
    const Palette& p = palette();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGui::Dummy(size);
    dl->AddRectFilled(at, ImVec2(at.x + size.x, at.y + size.y), ImGui::GetColorU32(p.card), kit::metrics().radiusCard);
    dl->AddRect(at, ImVec2(at.x + size.x, at.y + size.y), ImGui::GetColorU32(p.line), kit::metrics().radiusCard);
    {
        ImGui::PushFont(kit::strongFont(), kit::metrics().fontTitle);
        kit::textAt(dl, at.x + 11.0f, at.y + 19.0f, number, ImGui::GetColorU32(kit::toneColour(tone)));
        ImGui::PopFont();
    }
    kit::textAt(dl, at.x + 11.0f, at.y + 39.0f, words, ImGui::GetColorU32(p.textMuted));
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        tooltipUnformatted(tip.c_str());
    }
}

// How long each thing takes, the longest first.
void timeRows(std::vector<std::pair<std::string, double>> rows) {
    std::ranges::sort(rows, [](const auto& a, const auto& b) { return a.second > b.second; });
    double longest = 1e-6;
    for (const auto& r : rows) {
        longest = std::max(longest, r.second);
    }
    for (const auto& [name, value] : rows) {
        (void)kit::fieldRow(name);
        kit::meter(static_cast<float>(value / longest), fmt::format("{:.2f} ms", value));
    }
}

} // namespace

void ControlPanel::drawPerformanceDashboard(app::Engine& engine, const FrameStats& stats) {
    // The history, by time (ui/frame_graph.hpp: one classification for this panel and Perform's monitor).
    perfRing_.push(stats.frameIntervalMs, stats.gpuFrameMs, stats.cpuFrameMs);
    const PerformanceInsight& in = perfInsight;
    const double budget = in.budgetMs;
    const FrameGraph frames = perfRing_.graph(FrameSeries::Frame, perfGraphSeconds_, budget);

    // ---- now ----
    {
        std::vector<double> sorted = frames.ys;
        std::ranges::sort(sorted);
        const auto at = [&](double q) { return sorted.empty() ? 0.0 : sorted[static_cast<std::size_t>(q * static_cast<double>(sorted.size() - 1))]; };
        const std::string spread = fmt::format("A frame takes {}. One in twenty takes more than {}, and the longest took {}.", ms(at(0.5)), ms(at(0.95)), ms(at(1.0)));
        const float gap = 10.0f;
        const float wide = ImGui::GetContentRegionAvail().x;
        const int across = wide >= 300.0f ? 4 : 2;
        const float each = std::floor((wide - gap * static_cast<float>(across - 1)) / static_cast<float>(across));
        const double gpu = in.available ? in.medianGpuMs : stats.gpuFrameMs;
        const double cpu = in.available ? in.medianCpuMs : stats.cpuFrameMs;
        tile(each, fmt::format("{:.0f}", stats.fps), "fps", spread);
        ImGui::SameLine(0.0f, gap);
        tile(each, gpu < 0.0 ? "None" : ms(gpu), "GPU", "What the GPU takes for a frame, over the last two seconds", gpu > budget ? kit::Tone::Warning : kit::Tone::Plain);
        if (across == 4) {
            ImGui::SameLine(0.0f, gap);
        }
        tile(each, ms(cpu), "CPU", "What AV Gen works for a frame, without waiting, over the last two seconds", cpu > budget ? kit::Tone::Warning : kit::Tone::Plain);
        ImGui::SameLine(0.0f, gap);
        tile(each, std::to_string(frames.missX.size()), "late frames", fmt::format("In the last {:.0f} seconds", perfGraphSeconds_), frames.missX.empty() ? kit::Tone::Plain : kit::Tone::Warning);
        ImGui::Dummy(ImVec2(0.0f, 2.0f));
    }

    drawLivePerformance(stats);
    drawTimeSpent(stats);
    drawPerformanceDetail(engine, stats);
    drawForensicArms();
    drawOptimize();
}

// The graph: one series at a time, with the time a frame has, its long ones and its late ones.
void ControlPanel::drawLivePerformance(const FrameStats& stats) {
    static_cast<void>(stats);
    const PerformanceInsight& in = perfInsight;
    const double budget = in.budgetMs;
    kit::Heading state;
    if (in.available) {
        const double spare = budget - in.medianFrameMs;
        state = spare >= 0.0 ? kit::Heading{.text = fmt::format("{:.1f} ms a frame, {:.1f} ms spare", budget, spare)}
                             : kit::Heading{.text = fmt::format("{:.1f} ms a frame, over by {:.1f} ms", budget, -spare), .tone = kit::Tone::Warning};
        state.tooltip = fmt::format("For {:.0f} frames a second. A frame takes {} now.", in.targetFps, ms(in.medianFrameMs));
    }
    const std::string title = fmt::format("Last {:.0f} seconds", perfGraphSeconds_);
    if (!kit::beginCard({.id = "Last seconds", .title = title, .state = state})) {
        kit::endCard();
        return;
    }
    static constexpr kit::Segment kSeries[] = {{.label = "Frame", .tooltip = "From one picture to the next: what the audience sees"},
                                               {.label = "GPU", .tooltip = "What the GPU takes for a frame"},
                                               {.label = "CPU", .tooltip = "What AV Gen works for a frame, without waiting"}};
    if (const int pressed = kit::segmented("series", kSeries, 3, perfGraphSeries_); pressed >= 0) {
        perfGraphSeries_ = pressed;
    }
    ImGui::SameLine(0.0f, 12.0f);
    ImGui::SetNextItemWidth(-1.0f);
    kit::slider("##history", &perfGraphSeconds_, 5.0f, 30.0f, "%.0f s");

    const FrameSeries series = perfGraphSeries_ == 0 ? FrameSeries::Frame : perfGraphSeries_ == 1 ? FrameSeries::Gpu : FrameSeries::Cpu;
    const FrameGraph g = perfRing_.graph(series, perfGraphSeconds_, budget);
    const kit::PlotLook look;
    if (ImPlot::BeginPlot("##liveperf", ImVec2(-1, 130), ImPlotFlags_NoMenus | ImPlotFlags_NoBoxSelect | ImPlotFlags_NoLegend | ImPlotFlags_NoTitle)) {
        ImPlot::SetupAxes(nullptr, nullptr, ImPlotAxisFlags_NoTickLabels | ImPlotAxisFlags_NoTickMarks, ImPlotAxisFlags_None);
        ImPlot::SetupAxisFormat(ImAxis_Y1, "%.0f ms");
        ImPlot::SetupAxesLimits(-static_cast<double>(perfGraphSeconds_), 0.0, 0.0, g.peak * 1.15, ImPlotCond_Always);
        const auto colour = [](ImU32 c) { return ImGui::ColorConvertU32ToFloat4(c); };
        const double bx[2] = {-static_cast<double>(perfGraphSeconds_), 0.0};
        const double by[2] = {budget, budget};
        ImPlot::PlotLine("budget", bx, by, 2, {ImPlotProp_LineColor, colour(palette().warning)});
        if (!g.xs.empty()) {
            ImPlot::PlotLine("time", g.xs.data(), g.ys.data(), static_cast<int>(g.xs.size()), {ImPlotProp_LineColor, colour(palette().accent)});
        }
        if (!g.spikeX.empty()) {
            ImPlot::PlotScatter("long", g.spikeX.data(), g.spikeY.data(), static_cast<int>(g.spikeX.size()),
                                {ImPlotProp_Marker, ImPlotMarker_Circle, ImPlotProp_MarkerSize, 2.0f, ImPlotProp_MarkerFillColor, colour(palette().error),
                                 ImPlotProp_MarkerLineColor, colour(palette().error)});
        }
        if (!g.missX.empty()) {
            ImPlot::PlotScatter("late", g.missX.data(), g.missY.data(), static_cast<int>(g.missX.size()),
                                {ImPlotProp_Marker, ImPlotMarker_Circle, ImPlotProp_MarkerSize, 2.0f, ImPlotProp_MarkerFillColor, colour(palette().warning),
                                 ImPlotProp_MarkerLineColor, colour(palette().warning)});
        }
        ImPlot::EndPlot();
    }
    kit::muted(fmt::format("{} late, {} long", g.missX.size(), g.spikeX.size()));
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        tooltip("Late: the screen showed the frame before it again. Long: half as long again as most, but on time.");
    }
    helpMark("performance/diagnosis");
    kit::endCard();
}

// The GPU's time by kind of work, every step of it, and the CPU's.
void ControlPanel::drawTimeSpent(const FrameStats& stats) {
    const PerformanceInsight& in = perfInsight;
    const double gpu = in.available ? in.medianGpuMs : stats.gpuFrameMs;
    if (!kit::beginCard({.id = "Where the time goes", .title = "Where the time goes", .state = {.text = gpu >= 0.0 ? "GPU " + ms(gpu) : std::string()}})) {
        kit::endCard();
        return;
    }
    if (in.available && !in.gpuCategories.empty()) {
        timeRows(in.gpuCategories);
    } else {
        kit::muted("The GPU has not told yet");
    }
    if (renderer != nullptr) {
        // Summed per name, because several passes share one by design (two cascades, a bloom pyramid, a scene pass split
        // around the blended shapes).
        const std::vector<gpu::TimelineInterval> byLabel = rendering::sumByLabel(renderer->timeline().passes());
        double total = 0.0;
        std::vector<std::pair<std::string, double>> rows;
        for (const gpu::TimelineInterval& r : byLabel) {
            total += r.ms;
            rows.emplace_back(r.label, r.ms);
        }
        if (!rows.empty() && kit::cardPart("Every step", "Every GPU step", {.text = fmt::format("{}, {}", rows.size(), ms(total)), .tooltip = "In this frame"})) {
            timeRows(std::move(rows));
        }
        const rendering::CpuFrameBreakdown& cpu = renderer->stats().cpu;
        if (kit::cardPart("CPU", "CPU, making the picture", {.text = ms(cpu.totalMs), .tooltip = "In this frame"})) {
            std::vector<std::pair<std::string, double>> phases{
                {"Sending data", cpu.uploadsMs},     {"Lights", cpu.lightsMs},
                {"Objects", cpu.objectsMs},          {"Fields", cpu.fieldsMs},
                {"Simulation", cpu.simulationMs},    {"Particles", cpu.particlesMs},
                {"Made by rules", cpu.proceduralMs}, {"Blended shapes", cpu.sdfMs},
                {"Shadows", cpu.shadowEncodeMs},     {"Background", cpu.backgroundEncodeMs},
                {"Depth", cpu.depthEncodeMs},        {"Scene", cpu.sceneEncodeMs},
                {"Fog", cpu.volumeEncodeMs},         {"After-effects", cpu.postEncodeMs},
                {"Tone", cpu.tonemapEncodeMs},
            };
            // Said rather than hidden: what none of them accounts for is real time spent somewhere nobody has named.
            phases.emplace_back("The rest", cpu.unattributedMs());
            std::erase_if(phases, [](const auto& r) { return r.second < 0.005; }); // below what the clock can tell
            timeRows(std::move(phases));
        }
    }
    kit::endCard();
}

// What is in the picture: the counts, and each subsystem's own.
void ControlPanel::drawPerformanceDetail(app::Engine& engine, const FrameStats& stats) {
    if (!kit::beginCard({.id = "In the picture", .title = "In the picture", .state = {.text = fmt::format("{} x {}", stats.width, stats.height)}})) {
        kit::endCard();
        return;
    }
    const auto& pr = stats.procedural;
    kit::textRow("Draws", std::to_string(stats.drawCalls));
    kit::textRow("Triangles", count(stats.triangles));
    if (renderer != nullptr) {
        const auto& rs = renderer->stats();
        kit::textRow("Objects", std::to_string(rs.entities));
        kit::textRow("Lights", fmt::format("{}, {} things cast shadows", rs.shadedLights, rs.shadowCasters));
    }
    kit::textRow("Size", fmt::format("{} x {}", stats.width, stats.height));
    // §15-§17 / §41: why it looks softer than a moment ago. Said only when the two sizes differ.
    if (stats.sceneWidth > 0 && stats.sceneHeight > 0 && (stats.sceneWidth != stats.width || stats.sceneHeight != stats.height)) {
        kit::textRow("Drawn at", fmt::format("{} x {}, then sharpened", stats.sceneWidth, stats.sceneHeight), kit::Tone::Warning);
        kit::rowTip("The GPU has too much to do, so the picture is drawn smaller while you work. Renders are not. Settings > Live picture says how.");
    }
    (void)kit::fieldRow("Memory");
    {
        const float button = kit::buttonSize("Measure").x;
        ImGui::AlignTextToFramePadding();
        kit::muted(memoryReport.empty() ? "Not measured" : "Measured");
        if (onMeasureMemory) {
            kit::sameLineRight(button);
            if (kit::button("Measure", {.tooltip = "Asks the GPU once what it holds"})) {
                onMeasureMemory();
            }
        }
    }
    if (!memoryReport.empty()) {
        kit::muted(memoryReport, true);
    }
    kit::textRow("GPU", stats.adapter.empty() ? std::string("Not known") : fmt::format("{}, {}", stats.adapter, stats.backend));

    if (pr.objects > 0 && kit::cardPart("Made by rules", "Made by rules", {.text = fmt::format("{} copies", count(static_cast<double>(pr.instances)))})) {
        kit::textRow("Objects", std::to_string(pr.objects));
        kit::textRow("Copies", std::to_string(pr.instances));
        kit::textRow("Seen", fmt::format("{}, {} left out", pr.visibleInstances, pr.culledInstances));
        kit::textRow("Detail", fmt::format("{} / {} / {} / {}", pr.lodCounts[0], pr.lodCounts[1], pr.lodCounts[2], pr.lodCounts[3]));
        kit::rowTip("How many copies are drawn whole, and with less and less detail");
        kit::textRow("Triangles", fmt::format("{}, {} with the copies", count(pr.sourceTriangles), count(static_cast<double>(pr.logicalTriangles))));
        kit::textRow("Bent", std::to_string(pr.deformers));
        kit::textRow("Memory", mb(static_cast<double>(pr.instanceBufferBytes)));
        kit::textRow("CPU", fmt::format("{:.3f} ms", pr.cpuUpdateMs));
        // Culling (ADR-029): the counts come back from the GPU a frame or two late.
        if (pr.cullObjects > 0) {
            kit::textRow("Leaving out", fmt::format("{} objects, {:.3f} ms", pr.cullObjects, pr.cullMs));
        }
        if (pr.effectorObjects > 0 || pr.fieldDeformers > 0 || pr.pointObjects > 0) {
            kit::textRow("By fields", fmt::format("{} objects, {} copies, {} effectors, {:.3f} ms", pr.effectorObjects, pr.effectorInstances, pr.effectors, pr.effectorPassMs));
            kit::textRow("Bent by fields", fmt::format("{}, {} made of points", pr.fieldDeformers, pr.pointObjects));
        }
        // ADR-1116..1120: the systems made on the GPU hold memory the GPU counts but does not name.
        if (pr.generatorObjects > 0) {
            kit::textRow("Generators", fmt::format("{}, {} cells, {}, {:.3f} ms", pr.generatorObjects, pr.generatorCells, mb(static_cast<double>(pr.generatorBytes)), pr.generatorMs));
        }
    }
    // ADR-351: how much detail objects have, beside the copies' and not in it: the same question about other things.
    if (renderer != nullptr && renderer->stats().entityLod.drawables > 0) {
        const auto& el = renderer->stats().entityLod;
        if (kit::cardPart("Object detail", "Objects with less detail", {.text = fmt::format("{} of {}", el.demoted, el.drawables)})) {
            kit::textRow("Triangles", fmt::format("{} of {}, {:.1f}%", el.drawnTriangles, el.sourceTriangles, 100.0 * static_cast<double>(el.ratio())));
            kit::textRow("Detail", fmt::format("{} / {} / {} / {} / {}", el.rungs[0], el.rungs[1], el.rungs[2], el.rungs[3], el.rungs[4]));
            kit::textRow("Changed", std::to_string(el.changed));
            kit::textRow("Waiting", std::to_string(el.held));
            kit::rowTip("They keep the detail they had until the camera has moved far enough");
        }
    }
    if (stats.particles.systems > 0 && kit::cardPart("Particles", "Particles", {.text = fmt::format("{:.3f} ms", stats.particles.simulateMs)})) {
        kit::textRow("Systems", std::to_string(stats.particles.systems));
        kit::textRow("At most", std::to_string(stats.particles.capacity));
        kit::textRow("New ones", fmt::format("{} in this frame", stats.particles.emittedThisFrame));
    }
    if (stats.sdf.objects > 0 && kit::cardPart("Blended shapes", "Blended shapes", {.text = ms(stats.sdf.raymarchMs)})) {
        kit::textRow("Objects", fmt::format("{}: {} drawn by rays, {} as meshes", stats.sdf.objects, stats.sdf.raymarchObjects, stats.sdf.meshObjects));
        kit::textRow("Parts", std::to_string(stats.sdf.packedNodes));
        kit::textRow("Triangles", count(stats.sdf.meshTriangles));
        if (stats.sdf.sampledRays > 0) { // ADR-1002
            kit::textRow("Steps a ray", fmt::format("{:.1f}, {} at most", stats.sdf.avgSteps, stats.sdf.maxSteps));
            kit::textRow("Rays", fmt::format("{:.0f}% hit, {:.1f}% gave up, of {}", 100.0 * stats.sdf.hitRatio, 100.0 * stats.sdf.exhaustedRatio, stats.sdf.sampledRays));
        }
    }
    if (stats.simulation.grids > 0 && kit::cardPart("Simulation", "Simulation", {.text = mb(static_cast<double>(stats.simulation.stateBytes))})) {
        const auto& sim = stats.simulation;
        kit::textRow("Grids", std::to_string(sim.grids));
        kit::textRow("Agents", std::to_string(sim.agents));
        kit::textRow("Steps", std::to_string(sim.steps));
        kit::textRow("Kept", fmt::format("{}, {}{}", sim.checkpoints, mb(static_cast<double>(sim.checkpointBytes)), sim.restores > 0 ? ", one used to jump" : ""));
    }
    if (kit::cardPart("Sound", "Sound and routes")) {
        kit::textRow("Listening", fmt::format("{:.0f} us a step, {} steps", engine.stats().analysisHopMicros, engine.stats().analysisFrames));
        kit::textRow("Routes", fmt::format("{:.0f} us", engine.stats().modulationMicros));
        if (stats.fieldAudio.bound) {
            kit::textRow("For fields", fmt::format("{} rows, the newest {}, {}", stats.fieldAudio.rowsUploaded, stats.fieldAudio.newestRow, mb(static_cast<double>(stats.fieldAudio.ringBytes))));
        }
    }
    if (perfInsight.available) {
        for (const auto& [heading, lines] : perfInsight.resources) {
            if (kit::cardPart(("resources/" + heading).c_str(), heading, {.text = std::to_string(lines.size())})) {
                for (const std::string& line : lines) {
                    kit::muted(line, true);
                }
            }
        }
    }
    drawChosenDiagnostic();
    kit::endCard();
}

// The one chosen in World > Debug, as the renderer has it.
void ControlPanel::drawChosenDiagnostic() {
    if (renderer == nullptr || world.debug.selectedEntity.empty()) {
        return;
    }
    const auto* object = renderer->diagnosticObject(world.debug.selectedEntity);
    if (object == nullptr || !kit::cardPart("Chosen", "The chosen object", {.text = world.debug.selectedEntity})) {
        return;
    }
    const auto& frame = renderer->diagnosticFrame();
    const auto yes = [](bool b) { return b ? "Yes" : "No"; };
    kit::textRow("Number", fmt::format("{}, {}", object->entityIndex, !object->submitted ? std::string("not drawn") : fmt::format("slot {}", object->objectSlot)));
    kit::textRow("Frame", std::to_string(frame.frameIndex));
    kit::textRow("Place", fmt::format("{:.4f}, {:.4f}, {:.4f}", object->worldPosition.x, object->worldPosition.y, object->worldPosition.z));
    kit::textRow("From", fmt::format("{:.3f}, {:.3f}, {:.3f}", object->worldBoundsMin.x, object->worldBoundsMin.y, object->worldBoundsMin.z));
    kit::textRow("To", fmt::format("{:.3f}, {:.3f}, {:.3f}", object->worldBoundsMax.x, object->worldBoundsMax.y, object->worldBoundsMax.z));
    kit::textRow("In the view", fmt::format("{:.2f}, {:.2f}, {:.2f}, {:.2f}, {:.2f}, {:.2f}", object->frustumMargins[0], object->frustumMargins[1], object->frustumMargins[2],
                                            object->frustumMargins[3], object->frustumMargins[4], object->frustumMargins[5]));
    kit::rowTip("How far inside the left, right, lower, upper, near and far edges of the view it is");
    kit::textRow("Camera", fmt::format("{:.4f}, {:.4f}, {:.4f}", frame.cameraPosition.x, frame.cameraPosition.y, frame.cameraPosition.z));
    if (object->rigIndex != std::numeric_limits<std::uint32_t>::max()) {
        kit::textRow("Skeleton", fmt::format("{}, {} joints, pose {}, {:.4f} s", object->rigIndex, object->jointCount, object->paletteVersion, object->paletteTime));
    }
    kit::textRow("Seen", yes(object->visible));
    kit::textRow("Left out", object->cameraCulled ? fmt::format("Yes: {}", object->cullReason) : std::string("No"));
    kit::textRow("Drawn", yes(object->submitted));
    kit::textRow("Numbers fine", yes(object->finite), object->finite ? kit::Tone::Plain : kit::Tone::Bad);
    for (int row = 0; row < 4; ++row) {
        kit::textRow(row == 0 ? "Matrix" : "", fmt::format("{:.3f}  {:.3f}  {:.3f}  {:.3f}", object->worldMatrix[0][row], object->worldMatrix[1][row], object->worldMatrix[2][row],
                                                            object->worldMatrix[3][row]));
    }
}

// §13: the question after "the scene is most of it" is "of what", and a part switched off answers it. A ticked box is the
// one that takes something away.
void ControlPanel::drawForensicArms() {
    if (renderer == nullptr) {
        return;
    }
    rendering::SceneRenderer::PassToggles toggles = renderer->passToggles();
    // Asked of the renderer's own table, so a part added there can't be off without this saying so.
    int offNow = 0;
    for (const auto& entry : rendering::SceneRenderer::passArms()) {
        offNow += !(toggles.*(entry.flag)) ? 1 : 0;
    }
    const kit::Heading state = offNow > 0 ? kit::Heading{.text = fmt::format("{} off", offNow), .tone = kit::Tone::Warning} : kit::Heading{.text = "None off"};
    if (kit::beginCard({.id = "Switch a part off", .title = "Switch a part off", .state = state, .startsOpen = false})) {
        struct Part {
            const char* name;
            bool* on;
            const char* tip;
        };
        const Part parts[] = {
            {"Shadows", &toggles.shadows, "No shadow pictures are made"},
            {"Shadow mask", &toggles.shadowMask, "Shadows are worked out for each point instead"},
            {"Soft corners", &toggles.ao, "No darkening where things meet"},
            {"Fog", &toggles.volume, "No fog, clouds or aurora"},
            {"After-effects", &toggles.post, "None of them, and the tones are not fitted, so it is darker or lighter"},
            {"Edge smoothing", &toggles.antialias, "Only the smoothing at the very end, to see whether crawling edges come from it"},
            {"Leaving out", &toggles.culling, "Everything is drawn, also what the camera can't see"},
            {"Water", &toggles.water, "Water is not drawn"},
            {"See-through things", &toggles.transparency, "They are not drawn"},
            {"Particles", &toggles.particles, "They are not drawn and do not move on"},
            {"Animation", &toggles.animation, "Characters stand as they were made"},
            {"Hold still##animation", &toggles.animationMotion, "Every character keeps the pose it has now"},
            {"Hold the view##camera", &toggles.cameraMotion, "Things are drawn from where the camera is now. The sky, the fog and the particles go on with it."},
        };
        bool changed = false;
        const float wide = ImGui::GetContentRegionAvail().x;
        const int across = std::max(1, static_cast<int>(wide / 158.0f));
        const float left = ImGui::GetCursorPosX();
        int n = 0;
        for (const Part& part : parts) {
            if (n % across != 0) {
                ImGui::SameLine();
                ImGui::SetCursorPosX(left + wide * static_cast<float>(n % across) / static_cast<float>(across));
            }
            bool isOff = !*part.on;
            if (kit::check(part.name, &isOff)) {
                *part.on = !isOff;
                changed = true;
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                tooltipUnformatted(part.tip);
            }
            ++n;
        }
        if (changed) {
            renderer->setPassToggles(toggles);
        }
    }
    // Said also when the card is shut, because a picture with a part off is not the picture.
    if (offNow > 0) {
        kit::cardNote(kit::Tone::Warning, "This is not the whole picture: a part is off.");
        if (kit::button("Show all of it")) {
            renderer->setPassToggles(rendering::SceneRenderer::PassToggles{});
        }
    }
    kit::endCard();
}

void ControlPanel::drawOptimize() {
    if (!onOptimizeReview && optimizationStatus.empty()) {
        return;
    }
    if (kit::beginCard({.id = "Make it faster", .title = "Make it faster"})) {
        if (kit::button("Look for ideas...", {.tooltip = "Says what would save time, from what the last two seconds cost. Nothing changes until you choose it, and Undo takes it back."},
                        onOptimizeReview ? session::Gate::ok() : session::Gate{session::GateState::Hidden, "", {}})) {
            optimizeRows_ = onOptimizeReview();
            optimizeTicks_.assign(optimizeRows_.size(), 0);
            for (std::size_t k = 0; k < optimizeRows_.size(); ++k) {
                optimizeTicks_[k] = optimizeRows_[k].applicable && optimizeRows_[k].risk == "low" ? 1 : 0;
            }
            optimizeWanted_ = true;
        }
        if (!optimizationStatus.empty()) {
            kit::muted(optimizationStatus, true);
        }
    }
    kit::endCard();
    if (std::exchange(optimizeWanted_, false)) {
        ImGui::OpenPopup("Optimization review");
    }
    drawOptimizeReview();
}

void ControlPanel::drawOptimizeReview() {
    if (!kit::beginDialog(nullptr, "", "Optimization review", false, 600.0f, "Make it faster")) {
        return;
    }
    const PerformanceInsight& in = perfInsight;
    double saved = 0.0;
    std::vector<std::string> levers;
    for (std::size_t k = 0; k < optimizeRows_.size(); ++k) {
        if (optimizeTicks_[k] != 0 && optimizeRows_[k].applicable) {
            saved += optimizeRows_[k].lowMs;
            levers.push_back(optimizeRows_[k].lever);
        }
    }
    const auto said = [](const char* format, auto... values) {
        std::array<char, 160> line{};
        std::snprintf(line.data(), line.size(), format, values...);
        return std::string(line.data());
    };
    kit::beginDialogCard();
    kit::textRow("GPU now", said("%.2f ms of %.2f ms", in.medianGpuMs, in.budgetMs));
    kit::textRow("Saves", levers.empty() ? std::string("Nothing chosen") : said("About %.2f ms or more", saved),
                 levers.empty() ? kit::Tone::Muted : kit::Tone::Plain);
    if (ImGui::IsItemHovered()) {
        tooltip("An estimate, from the low end of each. Savings can overlap.");
    }
    kit::endDialogCard();
    kit::beginDialogCard();
    if (optimizeRows_.empty()) {
        kit::muted("There is nothing to suggest.");
    }
    const float most = std::max(120.0f, ImGui::GetMainViewport()->WorkSize.y * 0.45f);
    ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), ImVec2(FLT_MAX, most));
    if (!optimizeRows_.empty() && ImGui::BeginChild("##changes", ImVec2(ImGui::GetContentRegionAvail().x, 0.0f), ImGuiChildFlags_AutoResizeY)) {
        for (std::size_t k = 0; k < optimizeRows_.size(); ++k) {
            const OptimizeCandidateView& c = optimizeRows_[k];
            ImGui::PushID(static_cast<int>(k));
            bool ticked = optimizeTicks_[k] != 0;
            ImGui::BeginDisabled(!c.applicable);
            if (kit::check("##tick", &ticked)) {
                optimizeTicks_[k] = ticked ? 1 : 0;
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginGroup();
            ImGui::AlignTextToFramePadding();
            ImGui::TextWrapped("%s: %s", c.title.c_str(), c.suggestion.c_str());
            kit::muted(said("Costs %.2f ms, saves about %.2f to %.2f ms. ", c.costMs, c.lowMs, c.highMs) +
                           (c.applicable ? "Risk to the look: " + c.risk : std::string("It can't be changed from here")),
                       true);
            ImGui::EndGroup();
            if (ImGui::IsItemHovered()) {
                tooltipUnformatted(("How it was estimated: " + c.basis).c_str());
            }
            ImGui::PopID();
        }
    }
    if (!optimizeRows_.empty()) {
        ImGui::EndChild();
    }
    kit::endDialogCard();
    const std::array<kit::DialogButton, 2> buttons{{
        {"Cancel", kit::ButtonRole::Cancel},
        {"Apply", kit::ButtonRole::Primary,
         levers.empty() ? session::Gate{session::GateState::Disabled, "Choose a change first", {}} : session::Gate::ok()},
    }};
    const int pressed = kit::dialogFooter(buttons);
    if (pressed == 1 && onApplyOptimization) {
        onApplyOptimization(levers);
    }
    kit::endDialog(nullptr, "", pressed >= 0);
}

} // namespace avgen::ui
