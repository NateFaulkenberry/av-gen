#include "ui/graph_editor.hpp"

#include "ui/style.hpp"
#include "ui/kit/controls.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/menu.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/property_row_logic.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/theme.hpp"

#include "core/log.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>

namespace avgen::ui {

namespace {

constexpr float kNodeWidth = 168.0f;
constexpr float kRowHeight = 20.0f;
constexpr float kHeaderHeight = 26.0f;
constexpr float kPinRadius = 5.0f;

ImU32 colourForType(graph::PinType type) {
    switch (type) {
    case graph::PinType::Float:
    case graph::PinType::Int:
        return IM_COL32(150, 200, 255, 255);
    case graph::PinType::Vec2:
    case graph::PinType::Vec3:
        return IM_COL32(160, 255, 190, 255);
    case graph::PinType::Color:
        return IM_COL32(255, 210, 120, 255);
    case graph::PinType::Transform:
        return IM_COL32(220, 180, 255, 255);
    case graph::PinType::PointCloud:
        return IM_COL32(120, 220, 255, 255);
    case graph::PinType::Spline:
        return IM_COL32(255, 170, 200, 255);
    case graph::PinType::Field:
        return IM_COL32(255, 140, 90, 255);
    case graph::PinType::Mesh:
        return IM_COL32(200, 200, 200, 255);
    case graph::PinType::Sdf:
        return IM_COL32(150, 255, 240, 255);
    case graph::PinType::Material:
        return IM_COL32(255, 230, 160, 255);
    case graph::PinType::Particles:
        return IM_COL32(190, 160, 255, 255);
    case graph::PinType::Volume:
        return IM_COL32(140, 190, 210, 255);
    case graph::PinType::Bool:
        return IM_COL32(255, 150, 150, 255);
    case graph::PinType::String:
        return IM_COL32(180, 180, 160, 255);
    case graph::PinType::Any:
        break;
    }
    return IM_COL32(200, 200, 200, 255);
}

// The colour of a dot, dark enough on a light node and light enough on a dark one.
ImU32 pinColour(graph::PinType type) { return mixColour(colourForType(type), palette().text, 0.22f); }

ImVec2 toIm(const glm::vec2& v) {
    return ImVec2(v.x, v.y);
}

} // namespace

void GraphEditor::draw(graph::Graph* graph) {
    if (graph == nullptr) {
        kit::muted("This scene has no graph.", true);
        return;
    }
    const float side = kit::metrics().fieldHeight;
    {
        const kit::StrongScope strong;
        kit::words(graph->name, palette().text);
    }
    const auto some = [](std::size_t n, const char* one) { return fmt::format("{} {}{}", n, one, n == 1 ? "" : "s"); };
    kit::Line line(false);
    const std::string holds = some(graph->nodes.size(), "node") + ", " + some(graph->links.size(), "link");
    line.next(ImGui::CalcTextSize(holds.c_str()).x);
    kit::words(holds);
    const kit::ButtonLook add{.icon = kit::icon::kAdd};
    const kit::ButtonLook again{.icon = kit::icon::kAgain, .tooltip = "Make everything again from the first node on"};
    line.end(side + kit::buttonSize("Add node", add).x + kit::buttonSize("Run again", again).x + 2.0f * line.space);
    kit::iconButton("Help", kit::icon::kHelp,
                    "Click a dot, then a dot of the same colour on another node, to link them. Alt-click a dot on the left to take its link away. "
                    "Drag with the middle button to move around.",
                    session::Gate::ok(), palette().textMuted, ImVec2(side, side));
    line.next(kit::buttonSize("Add node", add).x);
    if (kit::button("Add node", add)) {
        ImGui::OpenPopup("add-node");
    }
    drawAddMenu(*graph);
    line.next(kit::buttonSize("Run again", again).x);
    if (kit::button("Run again", again) && onChanged) {
        graph->markAllDirty();
        onChanged();
    }
    if (!lastError_.empty()) {
        kit::cardNote(kit::Tone::Bad, lastError_);
    }

    const float inspectorWidth = 300.0f;
    const float canvasWidth = std::max(160.0f, ImGui::GetContentRegionAvail().x - inspectorWidth - kit::metrics().cardGap);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::BeginChild("canvas", ImVec2(canvasWidth, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    drawCanvas(*graph);
    ImGui::EndChild();
    ImGui::SameLine(0.0f, kit::metrics().cardGap);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, 0);
    ImGui::BeginChild("inspector", ImVec2(0, 0));
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    drawNodeInspector(*graph);
    ImGui::EndChild();
}

void GraphEditor::drawCanvas(graph::Graph& graph) {
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const ImVec2 size = ImGui::GetContentRegionAvail();
    canvasOrigin_ = glm::vec2(origin.x, origin.y);
    const Palette& pal = palette();
    const ImVec2 corner(origin.x + size.x, origin.y + size.y);
    draw->AddRectFilled(origin, corner, pal.ground, kit::metrics().radiusCard);

    // Pan with the middle mouse button or a drag on empty canvas.
    ImGui::InvisibleButton("canvas-bg", size, ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonMiddle);
    // The graph's background pans on a middle-drag, so it says so while one is happening. Not on
    // hover: a plain arrow over empty canvas is correct, and a permanent move cursor there would
    // claim the background is draggable with any button, which it is not.
    if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Middle)) {
        setHoverCursor(ImGuiMouseCursor_ResizeAll);
    }
    const bool canvasHovered = ImGui::IsItemHovered();
    if (canvasHovered && ImGui::IsMouseDragging(ImGuiMouseButton_Middle)) {
        const ImVec2 delta = ImGui::GetIO().MouseDelta;
        pan_ += glm::vec2(delta.x, delta.y);
    }
    if (canvasHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        selected_.clear();
    }
    // Grid.
    const float step = 32.0f * zoom_;
    const ImU32 grid = withAlpha(pal.line, 0.6f);
    for (float x = std::fmod(pan_.x, step); x < size.x; x += step) {
        draw->AddLine(ImVec2(origin.x + x, origin.y), ImVec2(origin.x + x, origin.y + size.y),
                      grid);
    }
    for (float y = std::fmod(pan_.y, step); y < size.y; y += step) {
        draw->AddLine(ImVec2(origin.x, origin.y + y), ImVec2(origin.x + size.x, origin.y + y),
                      grid);
    }

    draw->AddRect(origin, corner, pal.line, kit::metrics().radiusCard);

    graph::NodeRegistry& registry = graph::NodeRegistry::instance();
    rects_.clear();
    rects_.reserve(graph.nodes.size());

    // Nodes.
    for (graph::Node& node : graph.nodes) {
        const graph::NodeTypeInfo* info = registry.find(node.type);
        const std::size_t inputs = info != nullptr ? info->inputs.size() : 0;
        const std::size_t outputs = info != nullptr ? info->outputs.size() : 0;
        const float height = kHeaderHeight + kRowHeight * static_cast<float>(std::max(inputs, outputs)) + 8.0f;
        const glm::vec2 topLeft = glm::vec2(origin.x, origin.y) + pan_ + node.position * zoom_;
        const ImVec2 a = toIm(topLeft);
        const ImVec2 b = ImVec2(a.x + kNodeWidth * zoom_, a.y + height * zoom_);

        ImGui::SetCursorScreenPos(a);
        ImGui::PushID(node.name.c_str());
        ImGui::InvisibleButton("node", ImVec2(b.x - a.x, kHeaderHeight * zoom_));
        // A node's header is what moves it, and nothing said so: the pointer showed an arrow over
        // the one strip of a node that is draggable and an arrow over the rest of it too.
        if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
            setHoverCursor(ImGuiMouseCursor_ResizeAll);
        }
        if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
            const ImVec2 delta = ImGui::GetIO().MouseDelta;
            node.position += glm::vec2(delta.x, delta.y) / zoom_;
        }
        if (ImGui::IsItemClicked()) {
            selected_ = node.name;
        }
        ImGui::PopID();

        const bool isSelected = selected_ == node.name;
        const float round = kit::metrics().radiusCard;
        const float head = a.y + kHeaderHeight * zoom_;
        draw->AddRectFilled(a, b, pal.card, round);
        draw->AddRectFilled(a, ImVec2(b.x, head), pal.raised, round, ImDrawFlags_RoundCornersTop);
        draw->AddRect(a, b, isSelected ? pal.accent : pal.borderStrong, round, 0, isSelected ? 2.0f : 1.0f);
        {
            const kit::StrongScope strong;
            draw->PushClipRect(a, ImVec2(b.x - 6.0f, head), true);
            kit::textAt(draw, a.x + 10.0f, (a.y + head) * 0.5f, node.name, node.enabled ? pal.text : pal.textDisabled);
            draw->PopClipRect();
        }

        NodeRect rect;
        rect.name = node.name;
        rect.min = glm::vec2(a.x, a.y);
        rect.max = glm::vec2(b.x, b.y);
        for (std::size_t i = 0; i < inputs; ++i) {
            const ImVec2 p(a.x, a.y + (kHeaderHeight + kRowHeight * (static_cast<float>(i) + 0.5f)) * zoom_);
            draw->AddCircleFilled(p, kPinRadius, pinColour(info->inputs[i].type));
            kit::textAt(draw, p.x + 11.0f, p.y, info->inputs[i].name, pal.textMuted);
            rect.inputs.emplace_back(p.x, p.y);
        }
        for (std::size_t i = 0; i < outputs; ++i) {
            const ImVec2 p(b.x, a.y + (kHeaderHeight + kRowHeight * (static_cast<float>(i) + 0.5f)) * zoom_);
            draw->AddCircleFilled(p, kPinRadius, pinColour(info->outputs[i].type));
            const ImVec2 textSize = ImGui::CalcTextSize(info->outputs[i].name.c_str());
            kit::textAt(draw, p.x - 11.0f - textSize.x, p.y, info->outputs[i].name, pal.textMuted);
            rect.outputs.emplace_back(p.x, p.y);
        }
        rects_.push_back(std::move(rect));
    }

    // Links.
    for (const graph::Link& link : graph.links) {
        const glm::vec2 from = pinPosition(graph, link.fromNode, link.fromPin, false);
        const glm::vec2 to = pinPosition(graph, link.toNode, link.toPin, true);
        if (from == glm::vec2(0.0f) || to == glm::vec2(0.0f)) {
            continue;
        }
        const float dx = std::max(30.0f, std::abs(to.x - from.x) * 0.5f);
        draw->AddBezierCubic(toIm(from), ImVec2(from.x + dx, from.y), ImVec2(to.x - dx, to.y), toIm(to),
                             pal.textMuted, 2.0f);
    }

    // Pin interaction: click an output then an input (or the reverse) to connect.
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        for (const NodeRect& rect : rects_) {
            const graph::NodeTypeInfo* info = registry.find(graph.findNode(rect.name)->type);
            if (info == nullptr) {
                continue;
            }
            const auto hit = [&](const glm::vec2& p) {
                const float dx = mouse.x - p.x;
                const float dy = mouse.y - p.y;
                return dx * dx + dy * dy <= (kPinRadius + 3.0f) * (kPinRadius + 3.0f);
            };
            for (std::size_t i = 0; i < rect.outputs.size(); ++i) {
                if (!hit(rect.outputs[i])) {
                    continue;
                }
                if (!linkFromNode_.empty() && linkFromInput_) {
                    auto ok = graph.connect(rect.name, info->outputs[i].name, linkFromNode_, linkFromPin_);
                    lastError_ = ok ? std::string() : ok.error().message;
                    if (ok && onChanged) {
                        onChanged();
                    }
                    linkFromNode_.clear();
                } else {
                    linkFromNode_ = rect.name;
                    linkFromPin_ = info->outputs[i].name;
                    linkFromInput_ = false;
                }
            }
            for (std::size_t i = 0; i < rect.inputs.size(); ++i) {
                if (!hit(rect.inputs[i])) {
                    continue;
                }
                if (!linkFromNode_.empty() && !linkFromInput_) {
                    auto ok = graph.connect(linkFromNode_, linkFromPin_, rect.name, info->inputs[i].name);
                    lastError_ = ok ? std::string() : ok.error().message;
                    if (ok && onChanged) {
                        onChanged();
                    }
                    linkFromNode_.clear();
                } else if (ImGui::GetIO().KeyAlt) {
                    graph.disconnect(rect.name, info->inputs[i].name);
                    if (onChanged) {
                        onChanged();
                    }
                } else {
                    linkFromNode_ = rect.name;
                    linkFromPin_ = info->inputs[i].name;
                    linkFromInput_ = true;
                }
            }
        }
    }
    // The link being dragged.
    if (!linkFromNode_.empty()) {
        const glm::vec2 from = pinPosition(graph, linkFromNode_, linkFromPin_, linkFromInput_);
        if (from != glm::vec2(0.0f)) {
            draw->AddLine(toIm(from), ImGui::GetIO().MousePos, pal.accent, 2.0f);
        }
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
            linkFromNode_.clear();
        }
    }
}

glm::vec2 GraphEditor::pinPosition(const graph::Graph& graph, const std::string& node, const std::string& pin,
                                   bool input) const {
    const graph::NodeTypeInfo* info = nullptr;
    if (const graph::Node* n = graph.findNode(node)) {
        info = graph::NodeRegistry::instance().find(n->type);
    }
    if (info == nullptr) {
        return glm::vec2(0.0f);
    }
    const auto& pins = input ? info->inputs : info->outputs;
    for (std::size_t i = 0; i < pins.size(); ++i) {
        if (pins[i].name != pin) {
            continue;
        }
        for (const NodeRect& rect : rects_) {
            if (rect.name != node) {
                continue;
            }
            const auto& list = input ? rect.inputs : rect.outputs;
            if (i < list.size()) {
                return list[i];
            }
        }
    }
    return glm::vec2(0.0f);
}

void GraphEditor::drawAddMenu(graph::Graph& graph) {
    const kit::MenuLook look;
    if (!ImGui::BeginPopup("add-node")) {
        return;
    }
    kit::searchBox("##search", "Find a node", search_, sizeof(search_), 280.0f);
    const std::string needle(search_);
    graph::NodeRegistry& registry = graph::NodeRegistry::instance();
    ImGui::BeginChild("types", ImVec2(280, 320));
    graph::NodeCategory current = graph::NodeCategory::Generators;
    bool first = true;
    for (const graph::NodeTypeInfo* info : registry.types()) {
        if (!needle.empty() && info->type.find(needle) == std::string::npos &&
            info->label.find(needle) == std::string::npos) {
            continue;
        }
        if (first || info->category != current) {
            current = info->category;
            first = false;
            kit::muted(graph::nodeCategoryName(current));
        }
        if (ImGui::Selectable(((info->label.empty() ? info->type : info->label) + "##" + info->type).c_str())) {
            auto added = graph.addNode(info->type, {}, glm::vec2(40.0f, 40.0f) - pan_);
            if (added) {
                selected_ = (*added)->name;
                lastError_.clear();
                if (onChanged) {
                    onChanged();
                }
            } else {
                lastError_ = added.error().message;
            }
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::IsItemHovered() && !info->description.empty()) {
            tooltip("%s", info->description.c_str());
        }
    }
    ImGui::EndChild();
    ImGui::EndPopup();
}

void GraphEditor::drawNodeInspector(graph::Graph& graph) {
    graph::Node* node = graph.findNode(selected_);
    const bool none = node == nullptr;
    const graph::NodeTypeInfo* info = none ? nullptr : graph::NodeRegistry::instance().find(node->type);
    if (!kit::beginCard({.id = "Node", .title = none ? "No node chosen" : std::string_view(node->name), .state = {.text = none ? "" : "Node"}, .folds = false}) || none) {
        kit::endCard();
        return;
    }
    kit::textRow("Kind", info != nullptr && !info->label.empty() ? info->label : node->type, info == nullptr ? kit::Tone::Warning : kit::Tone::Plain);
    kit::rowTip(info == nullptr ? "This kind of node is not known here" : info->description.c_str());
    if (kit::checkRow("On", &node->enabled) && onChanged) {
        onChanged();
    }
    if (info != nullptr) {
        drawNodeValues(*node, *info);
    }
    if (kit::button("Delete", {.icon = kit::icon::kTrash})) {
        graph.removeNode(node->name);
        selected_.clear();
        if (onChanged) {
            onChanged();
        }
    }
    kit::endCard();
}

void GraphEditor::drawNodeValues(graph::Node& node, const graph::NodeTypeInfo& info) {
    bool changed = false;
    for (const graph::ParamInfo& param : info.params) {
        ImGui::PushID(param.name.c_str());
        (void)kit::fieldRow(kit::humaniseName(param.name));
        nlohmann::json& value = node.params[param.name];
        switch (param.type) {
        case graph::PinType::Bool: {
            bool b = value.is_boolean() ? value.get<bool>() : false;
            if (kit::check("##v", &b)) {
                value = b;
                changed = true;
            }
            break;
        }
        case graph::PinType::Int: {
            int v = value.is_number() ? value.get<int>() : 0;
            if (!param.choices.empty()) {
                std::vector<const char*> items;
                items.reserve(param.choices.size());
                for (const std::string& c : param.choices) {
                    items.push_back(c.c_str());
                }
                v = std::clamp(v, 0, static_cast<int>(items.size()) - 1);
                if (kit::combo("##v", &v, items.data(), static_cast<int>(items.size()))) {
                    value = v;
                    changed = true;
                }
            } else if (kit::number("##v", &v, static_cast<int>(param.min), static_cast<int>(param.max), "%d", 90.0f)) {
                value = v;
                changed = true;
            }
            break;
        }
        case graph::PinType::String: {
            char buffer[128] = "";
            const std::string text = value.is_string() ? value.get<std::string>() : std::string();
            std::snprintf(buffer, sizeof(buffer), "%s", text.c_str());
            if (ImGui::InputText("##v", buffer, sizeof(buffer))) {
                value = std::string(buffer);
                changed = true;
            }
            break;
        }
        case graph::PinType::Vec2:
        case graph::PinType::Vec3:
        case graph::PinType::Color: {
            const int n = param.type == graph::PinType::Vec2 ? 2 : 3;
            float v[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            if (value.is_array()) {
                for (int i = 0; i < n && i < static_cast<int>(value.size()); ++i) {
                    v[i] = value[static_cast<std::size_t>(i)].get<float>();
                }
            }
            const bool edited = param.type == graph::PinType::Color
                                    ? kit::colour("##v", v, false)
                                    : kit::numbers("##v", v, n, param.min, param.max, "%.2f", 0.05f);
            if (edited) {
                nlohmann::json arr = nlohmann::json::array();
                for (int i = 0; i < n; ++i) {
                    arr.push_back(v[i]);
                }
                value = std::move(arr);
                changed = true;
            }
            break;
        }
        default: {
            float f = value.is_number() ? value.get<float>() : 0.0f;
            const bool line = param.softMax > param.softMin && f >= param.softMin && f <= param.softMax; // a usual range to slide in
            if (line ? kit::slider("##v", &f, param.softMin, param.softMax, "%.3f", ImGuiSliderFlags_None, {param.min, param.max})
                     : kit::number("##v", &f, param.min, param.max, "%.3f", 110.0f, 0.05f)) {
                value = f;
                changed = true;
            }
            break;
        }
        }
        ImGui::PopID();
    }
    if (changed && onChanged) {
        onChanged();
    }
}

} // namespace avgen::ui
