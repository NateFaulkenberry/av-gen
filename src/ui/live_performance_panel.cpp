// ADR-1100/1101: the Live Performance section of the Performance panel, and the Optimize review.
//
// Everything visible here is controllable and named in plain words (the owner's UI rule): the graph's series and
// its history are choices, the inspector's sections open and close, and the Optimize review applies only what is
// ticked, writing the project's live ceilings -- never the scene -- with an Undo beside it.

#include "ui/control_panel.hpp"

#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/style.hpp"
#include "ui/kit/controls.hpp"

#include <imgui.h>
#include <implot.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cstdio>
#include <string>
#include <vector>

namespace avgen::ui {

namespace {
const ImVec4 kWarn{1.0f, 0.6f, 0.3f, 1.0f};
const ImVec4 kGood{0.45f, 0.85f, 0.5f, 1.0f};
} // namespace

void ControlPanel::drawLivePerformance(const FrameStats& stats) {
    // ---- the history, by time (ui/frame_graph.hpp: one classification for this panel and Perform's monitor) ----
    perfRing_.push(stats.frameIntervalMs, stats.gpuFrameMs, stats.cpuFrameMs);

    ImGui::SeparatorText("Live performance");
    const PerformanceInsight& in = perfInsight;
    const double budget = in.budgetMs;
    if (in.available) {
        const double current = in.medianFrameMs;
        ImGui::Text("Target %.0f fps   budget %.2f ms   now %.2f ms", in.targetFps, budget, current);
        ImGui::SameLine();
        const double headroom = budget - current;
        ImGui::TextColored(headroom >= 0.0 ? kGood : kWarn, "headroom %+.2f ms", headroom);
        if (ImGui::IsItemHovered()) {
            tooltip("The frame budget minus the median frame of the last two seconds. Below zero, frames are\n"
                    "arriving later than the target allows.");
        }
        ImGui::Text("GPU %.2f ms   CPU %.2f ms", in.medianGpuMs, in.medianCpuMs);
        if (ImGui::IsItemHovered()) {
            tooltip("Medians of the last two seconds. GPU is the timestamp span, capped by the frame interval\n"
                    "(consecutive frames overlap on the GPU). CPU is main-thread work, waits excluded.");
        }
    }

    // ---- the graph: one series at a time, with the budget, spikes and missed deadlines ----
    kit::radio("Frame", &perfGraphSeries_, 0);
    if (ImGui::IsItemHovered()) {
        tooltip("The time between presented frames: what the audience sees.");
    }
    ImGui::SameLine();
    kit::radio("GPU", &perfGraphSeries_, 1);
    if (ImGui::IsItemHovered()) {
        tooltip("The GPU's time per frame (the timestamp span).");
    }
    ImGui::SameLine();
    kit::radio("CPU", &perfGraphSeries_, 2);
    if (ImGui::IsItemHovered()) {
        tooltip("The main thread's work per frame, waits excluded.");
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120);
    ImGui::SliderFloat("History (s)", &perfGraphSeconds_, 5.0f, 30.0f, "%.0f s");
    {
        const FrameSeries series = perfGraphSeries_ == 0   ? FrameSeries::Frame
                                   : perfGraphSeries_ == 1 ? FrameSeries::Gpu
                                                           : FrameSeries::Cpu;
        const FrameGraph g = perfRing_.graph(series, perfGraphSeconds_, budget);
        const std::vector<double>&xs = g.xs, &ys = g.ys, &spikeX = g.spikeX, &spikeY = g.spikeY, &missX = g.missX,
                                 &missY = g.missY;
        const double peak = g.peak;
        if (ImPlot::BeginPlot("##liveperf", ImVec2(-1, 150), ImPlotFlags_NoMenus | ImPlotFlags_NoBoxSelect)) {
            ImPlot::SetupAxes("seconds ago", "ms", ImPlotAxisFlags_None, ImPlotAxisFlags_None);
            ImPlot::SetupAxesLimits(-static_cast<double>(perfGraphSeconds_), 0.0, 0.0, peak * 1.15, ImPlotCond_Always);
            if (!xs.empty()) {
                ImPlot::PlotLine(perfGraphSeries_ == 0 ? "frame" : perfGraphSeries_ == 1 ? "gpu" : "cpu", xs.data(),
                                 ys.data(), static_cast<int>(xs.size()));
            }
            const double bx[2] = {-static_cast<double>(perfGraphSeconds_), 0.0};
            const double by[2] = {budget, budget};
            ImPlot::PlotLine("budget", bx, by, 2);
            if (!spikeX.empty()) {
                ImPlot::PlotScatter("spike", spikeX.data(), spikeY.data(), static_cast<int>(spikeX.size()));
            }
            if (!missX.empty()) {
                ImPlot::PlotScatter("over budget", missX.data(), missY.data(), static_cast<int>(missX.size()));
            }
            ImPlot::EndPlot();
        }
        ImGui::TextDisabled("%zu over budget, %zu spikes in the last %.0f s", missX.size(), spikeX.size(),
                            static_cast<double>(perfGraphSeconds_));
        if (ImGui::IsItemHovered()) {
            tooltip("Over budget: a frame longer than the budget line (a red cross). Spike: a frame longer than\n"
                    "one and a half times the median that is still inside the budget (a circle).");
        }
    }

    // ---- GPU by category ----
    if (in.available && !in.gpuCategories.empty()) {
        if (ImGui::TreeNodeEx("GPU by category", ImGuiTreeNodeFlags_DefaultOpen)) {
            double total = 0.0;
            for (const auto& [name, ms] : in.gpuCategories) {
                total += ms;
            }
            for (const auto& [name, ms] : in.gpuCategories) {
                ImGui::Text("%-22s %6.2f ms", name.c_str(), ms);
                ImGui::SameLine(260);
                ImGui::ProgressBar(total > 0.0 ? static_cast<float>(ms / total) : 0.0f, ImVec2(-1, 0), "");
            }
            ImGui::TextDisabled("rolling medians of each pass group, the live profiler's categories");
            ImGui::TreePop();
        }
    }

    // ---- the resource inspector ----
    if (in.available && ImGui::TreeNode("Resources")) {
        for (const auto& [heading, lines] : in.resources) {
            if (ImGui::TreeNode(heading.c_str())) {
                for (const std::string& line : lines) {
                    ImGui::BulletText("%s", line.c_str());
                }
                ImGui::TreePop();
            }
        }
        if (onMeasureMemory && ImGui::Button("Measure memory")) {
            onMeasureMemory();
        }
        if (ImGui::IsItemHovered()) {
            tooltip("Reads the GPU's texture and buffer memory once (Dawn's own accounting). Not done every\n"
                    "frame, so it costs nothing while you are not asking.");
        }
        if (!memoryReport.empty()) {
            ImGui::TextWrapped("%s", memoryReport.c_str());
        }
        ImGui::TreePop();
    }

    // ---- Optimize ----
    if (onOptimizeReview && ImGui::Button("Optimize...")) {
        optimizeRows_ = onOptimizeReview();
        optimizeTicks_.assign(optimizeRows_.size(), 0);
        for (std::size_t k = 0; k < optimizeRows_.size(); ++k) {
            optimizeTicks_[k] = optimizeRows_[k].applicable && optimizeRows_[k].risk == "low" ? 1 : 0;
        }
        ImGui::OpenPopup("Optimization review");
    }
    if (ImGui::IsItemHovered()) {
        tooltip("Suggests changes from what the last two seconds cost, with an estimated saving each. Nothing changes "
                "until you tick and apply. Applying writes the project's live quality limits, never the scene, and "
                "Edit > Undo puts them back.");
    }
    if (!optimizationStatus.empty()) {
        ImGui::TextWrapped("%s", optimizationStatus.c_str());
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
