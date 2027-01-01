#pragma once

// A graph in a card: its ground is the window's, one thin line goes round it, and nothing is round that. One of these
// while the plot is drawn.

#include "ui/kit/page.hpp"
#include "ui/theme.hpp"

#include <implot.h>

namespace avgen::ui::kit {

class PlotLook {
public:
    PlotLook() {
        const Palette& p = palette();
        ImPlot::PushStyleColor(ImPlotCol_FrameBg, 0u);
        ImPlot::PushStyleColor(ImPlotCol_PlotBg, p.ground);
        ImPlot::PushStyleColor(ImPlotCol_PlotBorder, p.line);
        ImPlot::PushStyleColor(ImPlotCol_AxisText, p.textMuted);
        ImPlot::PushStyleColor(ImPlotCol_AxisGrid, p.line);
        ImPlot::PushStyleColor(ImPlotCol_LegendBg, 0u);
        ImPlot::PushStyleColor(ImPlotCol_LegendBorder, 0u);
        ImPlot::PushStyleColor(ImPlotCol_LegendText, p.textMuted);
        ImPlot::PushStyleVar(ImPlotStyleVar_PlotPadding, ImVec2(1.0f, 4.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    }
    ~PlotLook() {
        ImGui::PopStyleVar();
        ImPlot::PopStyleVar();
        ImPlot::PopStyleColor(8);
    }
    PlotLook(const PlotLook&) = delete;
    PlotLook& operator=(const PlotLook&) = delete;
};

} // namespace avgen::ui::kit
