// The Modulation panel (ControlPanel's): what moves the values, and where else control and pictures go. One switch, and a
// page for each: routes, sources, presets, shaders, the scene's objects, the keyed timeline, OSC and MIDI, outputs.

#include "ui/control_panel.hpp"

#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "scene/composition.hpp"
#include "ui/help_panel.hpp"
#include "ui/kit/controls.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/menu.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/plot_look.hpp"
#include "ui/kit/property_row_logic.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/live_tempo_row.hpp"
#include "ui/param_widget.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/ui_logic.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <implot.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace avgen::ui {

namespace {

session::Gate off(std::string why) { return session::Gate{session::GateState::Disabled, std::move(why), {}}; }

template <std::size_t N>
bool pickRow(const char* label, int* value, const char* const (&names)[N], const char* tip = nullptr, float width = -1.0f) {
    (void)kit::fieldRow(label, width);
    const bool changed = kit::combo((std::string("##") + label).c_str(), value, names, static_cast<int>(N));
    kit::rowTip(tip);
    return changed;
}

// A parameter's path in words, short enough for a row: "crane-a, position". The whole path is its tooltip.
std::string inWords(std::string_view path) {
    std::vector<std::string_view> parts;
    for (std::size_t from = 0; from <= path.size();) {
        const std::size_t slash = std::min(path.find('/', from), path.size());
        parts.push_back(path.substr(from, slash - from));
        from = slash + 1;
    }
    if (parts.size() < 2) {
        return std::string(path);
    }
    std::string leaf = kit::readableLabel(std::string(parts.back()), std::string(path));
    std::string out;
    for (std::size_t i = parts.size() > 2 ? 1 : 0; i + 1 < parts.size(); ++i) {
        out += (out.empty() ? "" : ", ") + std::string(parts[i]);
    }
    if (leaf.size() > 1 && leaf[0] >= 'A' && leaf[0] <= 'Z' && (leaf[1] < 'A' || leaf[1] > 'Z')) {
        leaf[0] = static_cast<char>(leaf[0] - 'A' + 'a');
    }
    return out + ", " + leaf;
}

std::string clock(double seconds) {
    const int whole = static_cast<int>(seconds);
    return fmt::format("{}:{:05.2f}", whole / 60, seconds - 60.0 * (whole / 60));
}

// The row's own id as its label, so a click on its words opens it; the chevron before it says which way it is.
bool opener(const char* label, bool& open, float width, float x, float midY, float height) {
    ImGui::SetCursorScreenPos(ImVec2(x, midY - height * 0.5f));
    const bool pressed = ImGui::InvisibleButton(label, ImVec2(std::max(20.0f, width), height), ImGuiButtonFlags_EnableNav);
    if (pressed) {
        open = !open;
    }
    ImGui::RenderNavCursor(ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax()), ImGui::GetItemID());
    kit::markAt(ImGui::GetWindowDrawList(), ImVec2(x + 8.0f, midY), open ? kit::icon::kChevronDown : kit::icon::kChevronRight,
                ImGui::GetColorU32(palette().textMuted));
    return pressed;
}

} // namespace

void ControlPanel::drawModulation(app::Engine& engine) {
    static constexpr kit::Segment kPages[] = {{"Routes"}, {"Sources"}, {"Presets"}, {"Shaders"}, {"Scene"}, {"Timeline"}, {"Control"}, {"Outputs"}};
    constexpr int kCount = static_cast<int>(std::size(kPages));
    if (std::exchange(routesTabWanted_, false)) {
        modulationPage_ = 0;
    }
    const float wide = ImGui::GetContentRegionAvail().x;
    float one = 0.0f;
    for (const kit::Segment& s : kPages) {
        one += std::ceil(ImGui::CalcTextSize(s.label).x) + 20.0f;
    }
    const float help = kit::metrics().valueAction + 8.0f;
    const bool inOne = one + help <= wide;
    ImGui::SetNextItemWidth(wide - help);
    if (const int pressed = kit::segmented("modulation-page", kPages, kCount, modulationPage_, inOne ? 0 : 4); pressed >= 0) {
        modulationPage_ = pressed;
    }
    if (modulationPage_ == 0 && inOne && wide - one - help > 320.0f) { // room for it on the same line
        ImGui::SameLine(0.0f, 0.0f);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + wide - one - help - 306.0f);
        drawAllRoutes(engine, 300.0f);
    }
    helpMark(modulationPage_ == 3 ? "shaders/overview" : "modulation/overview");
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    switch (modulationPage_) {
    case 0:
        if (!(inOne && wide - one - help > 320.0f)) {
            drawAllRoutes(engine, std::min(wide, 340.0f));
        }
        drawRoutesTab(engine);
        break;
    case 1: drawSourcesTab(engine); break;
    case 2: drawPresetsTab(engine); break;
    case 3: drawShadersTab(engine); break;
    case 4: drawSceneTab(engine); break;
    case 5: drawTimelineTab(engine); break;
    case 6: drawControlTab(engine); break;
    default:
        drawOutputs();
        drawShare();
        break;
    }
}

// Every route's amount is multiplied by this. A session-wide scale, not saved with the project.
void ControlPanel::drawAllRoutes(app::Engine& engine, float width) {
    ImGui::AlignTextToFramePadding();
    kit::muted("All routes");
    ImGui::SameLine(0.0f, 10.0f);
    ImGui::SetNextItemWidth(std::max(120.0f, width - ImGui::CalcTextSize("All routes").x - 10.0f));
    kit::slider("##all-routes", &engine.modulator().masterGain, 0.0f, 3.0f, "%.2f");
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        tooltip("How strongly every route moves its value. It is not kept with the project.");
    }
}

void ControlPanel::drawRoutesTab(app::Engine& engine) {
    using namespace params;
    auto& bus = engine.signals();
    auto& paramSet = engine.params();
    auto& modulator = engine.modulator();

    // ADR-2980: each edit made here is one history entry. The routes as they are at the start of a press are what an
    // undo puts back; the entry is pushed when the drag is released or the click or choice lands (`end`, below).
    const double now = ImGui::GetTime();
    routeRemove_.tick(now);
    // Only a gesture on this list is one: a press over its window, or one of its own widgets active. A press or a text
    // field anywhere else (the chat composer stays active after Send) must not open an entry, or the routes an agent
    // adds meanwhile -- already in its request's entry -- would be pushed again as the person's "Edit routes".
    // A combo's or a menu's popup counts as the list's own: it is opened from it (its parent chain leads back).
    const ImGuiWindow* list = ImGui::GetCurrentWindow()->RootWindow;
    const ImGuiContext& gui = *ImGui::GetCurrentContext();
    const auto ofList = [list](const ImGuiWindow* w) {
        for (int depth = 0; w != nullptr && depth < 16; ++depth, w = w->ParentWindow) {
            if (w->RootWindow == list) {
                return true;
            }
        }
        return false;
    };
    const bool activeHere = gui.ActiveId != 0 && ofList(gui.ActiveIdWindow);
    const bool pointerPressed = ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ofList(gui.HoveredWindow);
    const bool inputHeld = activeHere || (pointerPressed && ImGui::IsMouseDown(ImGuiMouseButton_Left));
    routeEdits_.begin(modulator.routes(), pointerPressed, inputHeld);
    const auto recordStructural = [&](std::string label, std::vector<ModRoute> before) {
        if (edits != nullptr) {
            edits->history().push(routeEditCommand(std::move(label), std::move(before), modulator.routes(), engine.timeline()));
        }
        routeEdits_.reset();
    };
    // The path filter: set when Studio opens this list at a route (a route badge, Go to, Create's Reactivity rows).
    const std::size_t total = modulator.routes().size();
    if (!routesFilterPath_.empty()) {
        ImGui::AlignTextToFramePadding();
        kit::strong(routesFilterTitle(routesFilterPath_));
        ImGui::SameLine();
        if (kit::button("Show all")) {
            routesFilterPath_.clear();
        }
        std::size_t matching = 0;
        for (const ModRoute& r : modulator.routes()) {
            matching += r.target == routesFilterPath_ ? 1 : 0;
        }
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        kit::muted(routesCountText(matching, total));
    }

    // ---- add route ----
    // The picker shows each signal's name with what it is beside it (`ui::routeSourceItem`); the route stores the name.
    {
        const std::vector<std::string> sourceItems = ui::routeSourceItems(bus);
        newRouteSource_ = std::clamp(newRouteSource_, 0, std::max(0, static_cast<int>(sourceItems.size()) - 1));
        const float wide = ImGui::GetContentRegionAvail().x;
        const float button = kit::buttonSize("Add route").x;
        const float field = std::clamp((wide - button - 16.0f - 4.0f * 8.0f) * 0.5f, 90.0f, 240.0f);
        ImGui::SetNextItemWidth(field);
        const std::string now = bus.size() > 0 ? bus.infos()[static_cast<std::size_t>(newRouteSource_)].name : std::string("No signals");
        if (kit::beginCombo("##src", now, ImGuiComboFlags_HeightLarge)) {
            for (int i = 0; i < static_cast<int>(sourceItems.size()); ++i) {
                ImGui::PushID(i);
                if (ImGui::Selectable(sourceItems[static_cast<std::size_t>(i)].c_str(), i == newRouteSource_)) {
                    newRouteSource_ = i;
                }
                if (i == newRouteSource_ && ImGui::IsWindowAppearing()) {
                    ImGui::SetScrollHereY(0.5f);
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(16.0f, ImGui::GetFrameHeight()));
        kit::markAt(ImGui::GetWindowDrawList(), ImVec2(at.x + 8.0f, at.y + ImGui::GetFrameHeight() * 0.5f), kit::icon::kForward,
                    ImGui::GetColorU32(palette().textMuted));
        ImGui::SameLine();
        // The target is chosen in the tree Inspect lists every value in (ADR-3443).
        ImGui::SetNextItemWidth(field);
        newRoutePicker_.field("##dst", engine, newRouteTarget_);
        ImGui::SameLine();
        const session::Gate can = bus.size() == 0                               ? off("There are no signals.")
                                  : paramSet.find(newRouteTarget_) == nullptr ? off("Choose a value to move first.")
                                                                                : session::Gate::ok();
        if (kit::button("Add route", {}, can)) {
            ModRoute r;
            r.source = bus.infos()[static_cast<std::size_t>(newRouteSource_)].name;
            r.target = newRouteTarget_;
            r.amount = 1.0f;
            r.chain.attackMs = 20.0f;
            r.chain.decayMs = 200.0f;
            std::vector<ModRoute> before = modulator.routes();
            modulator.addRoute(r);
            engine.rebind();
            recordStructural("Add route " + routeTitle(r), std::move(before));
        }
        const std::string count = fmt::format("{} route{}", total, total == 1 ? "" : "s");
        if (routesFilterPath_.empty() && 2.0f * field + button + 16.0f + 4.0f * 8.0f + ImGui::CalcTextSize(count.c_str()).x + 12.0f < wide) {
            kit::sameLineRight(ImGui::CalcTextSize(count.c_str()).x);
            ImGui::AlignTextToFramePadding();
            kit::muted(count);
        }
    }

    // ---- route list ----
    static const char* const ops[] = {"Add", "Multiply", "Replace", "The lower", "The higher"};
    static const char* const curves[] = {"Straight", "Power", "Logarithm", "Exponential", "S shape"};
    static const char* const envelopes[] = {"No", "Peak hold", "Steady fall"};
    auto& routes = modulator.routes();
    // ADR-902: each route's liveness verdict, shown beside its header the way "[ignored]" is shown
    // beside an inert parameter. A route that changed is re-checked at once; every route is re-checked
    // about once a second besides, because a rule also reads the scene. ADR-1802: that refresh is a
    // slice of rows per frame (`LivenessSweep`), not every route in one frame.
    {
        const auto& registry = liveness::Registry::standard();
        std::optional<scene::SceneLivenessFacts> facts; // built only on a frame that checks something
        const auto check = [&](std::size_t i) {
            if (!facts) {
                facts.emplace(engine.livenessInputs());
            }
            auto findings = registry.checkRoute(routes[i], *facts);
            findings.insert(findings.end(), routeLivenessSet_.routes[i].begin(), routeLivenessSet_.routes[i].end());
            routeLiveness_[i] = RouteLivenessRow{routeSignature(routes[i]), routeBadge(findings)};
        };
        if (routeLiveness_.size() != routes.size()) { // a load, an add, a delete: everything, now
            routeLivenessSet_ = registry.checkSet(routes, engine.timeline().tracks());
            routeLiveness_.assign(routes.size(), RouteLivenessRow{});
            for (std::size_t i = 0; i < routes.size(); ++i) {
                check(i);
            }
            routeLivenessSweep_ = LivenessSweep{};
        } else {
            std::vector<std::size_t> changed;
            for (std::size_t i = 0; i < routes.size(); ++i) {
                if (routeLiveness_[i].signature != routeSignature(routes[i])) {
                    changed.push_back(i);
                }
            }
            const LivenessSweep::Slice slice = routeLivenessSweep_.next(routes.size());
            // The set rules (a later Replace on the same target) read every route and the tracks: re-judged when a
            // route changed and once per sweep.
            if (!changed.empty() || slice.completesSweep) {
                routeLivenessSet_ = registry.checkSet(routes, engine.timeline().tracks());
            }
            for (const std::size_t i : changed) {
                check(i);
            }
            for (std::size_t k = 0; k < slice.count; ++k) {
                check((slice.first + k) % routes.size());
            }
        }
    }
    // The depth combo's entries, built once per draw and shared by every route (the bus's names, sorted). Rebuilding
    // and sorting them for each route cost Talking Heads' ~1,200 routes x ~200 signals some 30 ms of UI a frame and
    // took its live run off its deadline; a route whose depth source the bus does not carry builds its own list.
    const std::vector<std::string> sharedDepthChoices = depthSourceChoices(bus);
    std::vector<const char*> sharedDepthLabels;
    sharedDepthLabels.reserve(sharedDepthChoices.size());
    for (const std::string& c : sharedDepthChoices) {
        sharedDepthLabels.push_back(c.c_str());
    }
    // ADR-1802: a row scrolled out of view is a spacer of the height it had when last drawn: drawing all of a project's
    // thousand routes was some milliseconds of every live frame.
    if (routeRowHeights_.size() != routes.size()) {
        routeRowHeights_.assign(routes.size(), 0.0f);
    }
    const float rowSpacing = ImGui::GetStyle().ItemSpacing.y;
    int removeIndex = -1;
    int copyIndex = -1;
    if (!routesFilterPath_.empty() && std::none_of(routes.begin(), routes.end(), [&](const ModRoute& r) {
            return r.target == routesFilterPath_;
        })) {
        kit::muted("No routes");
    }
    for (std::size_t i = 0; i < routes.size(); ++i) {
        auto& route = routes[i];
        if (!routesFilterPath_.empty() && route.target != routesFilterPath_) {
            continue;
        }
        // A click on a route in the World panel's "Moved by" list lands here (ADR-211): open it,
        // scroll it into view and mark it, then clear the request so it fires once. Matched on
        // (source, target) rather than an index, because both panels redraw from the same live list
        // and an index is stale the moment a route above it is deleted.
        const bool focused = world.wantsRouteFocus() &&
                             (world.focusRouteSource.empty() || route.source == world.focusRouteSource) &&
                             route.target == world.focusRouteTarget;
        if (const float h = routeRowHeights_[i]; !focused && h > 0.0f && !ImGui::IsRectVisible(ImVec2(1.0f, h))) {
            ImGui::Dummy(ImVec2(1.0f, h));
            continue;
        }
        const float rowTop = ImGui::GetCursorPosY();
        ImGui::PushID(static_cast<int>(i));
        ImGuiStorage* kept = ImGui::GetStateStorage();
        const ImGuiID openId = ImGui::GetID("open");
        if (focused) {
            kept->SetBool(openId, true);
            world.focusRouteSource.clear();
            world.focusRouteTarget.clear();
            ImGui::SetScrollHereY(0.35f);
            routeMarked_ = routeSignature(route);
        }
        bool open = kept->GetBool(openId, false);
        kit::beginCard({.id = "route", .folds = false});
        {
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const float width = ImGui::GetContentRegionAvail().x;
            const float height = ImGui::GetFrameHeight();
            const float midY = at.y + height * 0.5f;
            const float right = at.x + width;
            const float side = kit::metrics().valueAction;
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const bool oneLine = width >= 620.0f;
            const float marks = 2.0f * side + 4.0f;
            const float out = 58.0f;
            const float amount = oneLine ? std::clamp(width * 0.27f, 190.0f, 320.0f) : 0.0f;
            const float words = right - marks - (oneLine ? out + amount + 20.0f : 8.0f) - at.x;
            const std::string header = route.source + " -> " + route.target;

            opener(header.c_str(), open, words, at.x, midY, height);
            const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal);
            kept->SetBool(openId, open);
            ImGui::SetCursorScreenPos(ImVec2(at.x + 24.0f, at.y));
            kit::check("##on", &route.enabled);
            float x = at.x + 48.0f;
            const float end = at.x + words;
            const ImU32 ink = ImGui::GetColorU32(!route.enabled ? palette().textMuted : routeMarked_ == routeSignature(route) ? palette().accent : palette().text);
            const auto measure = [](std::string_view s) { return ImGui::CalcTextSize(s.data(), s.data() + s.size()).x; };
            const float sourceWidth = std::clamp((end - x) * 0.34f, 60.0f, 190.0f);
            kit::textAt(dl, x, midY, kit::ellipsize(route.source, sourceWidth, measure), ink);
            x += sourceWidth + 8.0f;
            kit::markAt(dl, ImVec2(x + 8.0f, midY), kit::icon::kForward, ImGui::GetColorU32(palette().textMuted));
            x += 24.0f;
            // What is wrong with it, or which plan made it, at the end of the words.
            const RouteBadge* badge = i < routeLiveness_.size() && routeLiveness_[i].badge.show ? &routeLiveness_[i].badge : nullptr;
            const RoutePlanNote note = routePlanNote(route, engine.directingPlans());
            float wordsEnd = end - 8.0f;
            const auto said = [&](const std::string& text, ImU32 colour, const std::string& why) {
                const std::string shown = kit::ellipsize(text, std::max(40.0f, (wordsEnd - x) * 0.5f), measure);
                const float w = measure(shown);
                kit::textAt(dl, wordsEnd - w, midY, shown, ImGui::GetColorU32(colour));
                if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) &&
                    ImGui::IsMouseHoveringRect(ImVec2(wordsEnd - w, at.y), ImVec2(wordsEnd, at.y + height))) {
                    tooltipUnformatted(why.c_str());
                }
                wordsEnd -= w + 10.0f;
            };
            if (badge != nullptr) {
                said(badge->dead ? "Does nothing" : "Check it", kit::toneColour(badge->dead ? kit::Tone::Bad : kit::Tone::Warning), badge->tooltip);
            }
            if (note.show) { // ADR-924: the plan's reason on hover
                said(note.text, palette().textMuted, note.tooltip);
            }
            kit::textAt(dl, x, midY, kit::ellipsize(inWords(route.target), std::max(20.0f, wordsEnd - x), measure), ink);
            if (hovered && ImGui::GetIO().MousePos.x < wordsEnd) {
                // What the source is, in words, for a route whose name alone does not say it.
                const auto id = bus.find(route.source);
                const std::string label = id && !bus.info(*id).label.empty() ? route.source + ": " + bus.info(*id).label : route.source;
                ui::tooltip("%s\n%s", label.c_str(), route.target.c_str());
            }

            const auto drawAmount = [&](float w) {
                route.amount = sanitiseFinite(route.amount);
                const auto [lo, hi] = routeAmountBounds(route);
                ImGui::SetNextItemWidth(w);
                kit::slider("##amount", &route.amount, lo, hi, "%.3f");
            };
            const auto drawOut = [&](float edge, float middle) {
                const kit::MonoScope mono;
                const std::string moved = fmt::format("{:+.2f}", route.lastOutput);
                kit::textAt(dl, edge - ImGui::CalcTextSize(moved.c_str()).x, middle, moved, ImGui::GetColorU32(route.enabled ? palette().text : palette().textMuted));
            };
            // Two clicks: the first arms, the second removes. It disarms when the pointer leaves the button or after a
            // few seconds.
            const std::uint64_t identity = routeSignature(route);
            const bool removeArmed = routeRemove_.armedFor(i, identity);
            if (oneLine) {
                ImGui::SetCursorScreenPos(ImVec2(end + 4.0f, at.y));
                drawAmount(amount);
                if (!removeArmed) {
                    drawOut(right - marks - 10.0f, midY);
                }
            }
            bool removePressed = false;
            if (removeArmed) {
                const float w = kit::buttonSize("Remove?###remove", {.kind = kit::ButtonKind::Danger}).x;
                ImGui::SetCursorScreenPos(ImVec2(right - w, at.y));
                removePressed = kit::button("Remove?###remove", {.kind = kit::ButtonKind::Danger});
            } else {
                ImGui::SetCursorScreenPos(ImVec2(right - marks, midY - side * 0.5f));
                if (kit::iconButton("Copy", kit::icon::kCopy, "Copy")) {
                    copyIndex = static_cast<int>(i);
                }
                ImGui::SetCursorScreenPos(ImVec2(right - side, midY - side * 0.5f));
                removePressed = kit::iconButton("Remove", kit::icon::kTrash, "Remove");
            }
            const bool onRemove = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
            if (removePressed && routeRemove_.click(i, identity, now)) {
                removeIndex = static_cast<int>(i);
            }
            if (removeArmed && !onRemove) {
                routeRemove_.pointerLeft();
            }
            ImGui::SetCursorScreenPos(at);
            ImGui::Dummy(ImVec2(width, height));
            if (!oneLine) {
                const ImVec2 under = ImGui::GetCursorScreenPos();
                ImGui::SetCursorScreenPos(ImVec2(under.x + 48.0f, under.y));
                drawAmount(std::max(100.0f, width - 48.0f - out - 8.0f));
                drawOut(right, under.y + height * 0.5f);
                ImGui::SetCursorScreenPos(under);
                ImGui::Dummy(ImVec2(width, height));
            }
        }
        if (open) {
            const float inside = ImGui::GetContentRegionAvail().x;
            const ImVec2 line = ImGui::GetCursorScreenPos();
            ImGui::GetWindowDrawList()->AddLine(ImVec2(line.x, line.y + 1.0f), ImVec2(line.x + inside, line.y + 1.0f), ImGui::GetColorU32(palette().line));
            ImGui::Dummy(ImVec2(0.0f, 4.0f));
            const auto how = [&] {
                kit::muted("How it moves the value");
                int op = static_cast<int>(route.op);
                if (pickRow("Does", &op, ops)) {
                    route.op = static_cast<ModOp>(op);
                    engine.rebind();
                }
                bool bipolar = route.polarity == Polarity::Bipolar;
                if (kit::checkRow("Both ways", &bipolar, "Below the middle it moves the value the other way")) {
                    route.polarity = bipolar ? Polarity::Bipolar : Polarity::Unipolar;
                }
                int curve = static_cast<int>(route.chain.curve);
                (void)kit::fieldRow("Curve");
                const float room = ImGui::CalcItemWidth();
                ImGui::SetNextItemWidth(room - 68.0f);
                if (kit::combo("##Curve", &curve, curves, static_cast<int>(std::size(curves)))) {
                    route.chain.curve = static_cast<CurveType>(curve);
                }
                ImGui::SameLine(0.0f, 8.0f);
                kit::number("##curve-amount", &route.chain.curveAmount, 0.1f, 5.0f, "%.2f", 60.0f);
            };
            const auto time = [&] {
                kit::muted("Over time");
                kit::sliderRow("Rise", &route.chain.attackMs, 0.0f, 2000.0f, "%.0f ms", "How long it takes to follow the sound up", ImGuiSliderFlags_Logarithmic);
                kit::sliderRow("Fall", &route.chain.decayMs, 0.0f, 5000.0f, "%.0f ms", "How long it takes to come back down", ImGuiSliderFlags_Logarithmic);
                int env = static_cast<int>(route.chain.envelope);
                const bool holds = route.chain.envelope != EnvelopeMode::None;
                (void)kit::fieldRow("Hold peaks");
                const float room = ImGui::CalcItemWidth();
                ImGui::SetNextItemWidth(holds ? room - 76.0f : room);
                if (kit::combo("##Hold peaks", &env, envelopes, static_cast<int>(std::size(envelopes)))) {
                    route.chain.envelope = static_cast<EnvelopeMode>(env);
                }
                if (holds) {
                    ImGui::SameLine(0.0f, 8.0f);
                    kit::number("##fall", &route.chain.envelopeFallPerSecond, 0.1f, 20.0f, "%.1f /s", 68.0f);
                }
                // ADR-900: the delay stage.
                kit::sliderRow("Delay", &route.chain.delayMs, 0.0f, ProcessorChain::kMaxDelayMs, "%.0f ms",
                               "It answers the sound as it was this long ago", ImGuiSliderFlags_Logarithmic);
            };
            const auto range = [&] {
                kit::muted("Range");
                // ADR-1182: the normalise stage.
                kit::sliderRow("Even out", &route.chain.normalizeSeconds, 0.0f, 120.0f, "%.1f s",
                               "A quiet part moves it as far as a loud one: it is measured against the loudest of this many seconds. 0 is off.");
                // ADR-1041 / ADR-1161: the integrate stage and its bounds.
                kit::checkRow("Add up", &route.chain.integrate, "The value keeps what it has and goes on from there, so the sound sets how fast it moves");
                if (route.chain.integrate) {
                    bool bounded = std::isfinite(route.chain.integrateMin) || std::isfinite(route.chain.integrateMax);
                    if (kit::checkRow("Stops at ends", &bounded, "It stops there, and turns back as soon as the sound does")) {
                        route.chain.integrateMin = bounded ? 0.0f : -std::numeric_limits<float>::infinity();
                        route.chain.integrateMax = bounded ? 1.0f : std::numeric_limits<float>::infinity();
                    }
                    if (bounded) {
                        float bounds[2] = {route.chain.integrateMin, route.chain.integrateMax};
                        (void)kit::fieldRow("The ends");
                        if (kit::numbers("##ends", bounds, 2, -1.0e6f, 1.0e6f, "%.2f", 0.01f)) {
                            route.chain.integrateMin = std::min(bounds[0], bounds[1]);
                            route.chain.integrateMax = std::max(bounds[0], bounds[1]);
                        }
                    }
                }
                // ADR-900: the depth source.
                const bool onBus = route.depthSource.empty() ||
                                   std::binary_search(sharedDepthChoices.begin() + 1, sharedDepthChoices.end(),
                                                      route.depthSource);
                std::vector<std::string> ownChoices;
                std::vector<const char*> ownLabels;
                if (!onBus) {
                    ownChoices = depthSourceChoices(bus, route.depthSource);
                    ownLabels.reserve(ownChoices.size());
                    for (const std::string& c : ownChoices) {
                        ownLabels.push_back(c.c_str());
                    }
                }
                const std::vector<std::string>& choices = onBus ? sharedDepthChoices : ownChoices;
                const std::vector<const char*>& labels = onBus ? sharedDepthLabels : ownLabels;
                int depth = depthSourceIndex(choices, route.depthSource);
                (void)kit::fieldRow("Depth from");
                if (kit::combo("##Depth from", &depth, labels.data(), static_cast<int>(labels.size()))) {
                    route.depthSource = depth == 0 ? std::string() : choices[static_cast<std::size_t>(depth)];
                    engine.rebind(); // the depth signal is resolved at bind
                }
                kit::rowTip("Another signal that says how far this one may move the value");
                if (!route.depthSource.empty()) {
                    float depths[2] = {route.depthMin, route.depthMax};
                    (void)kit::fieldRow("Depth");
                    if (kit::numbers("##depths", depths, 2, -1.0f, 2.0f, "%.2f", 0.01f)) {
                        route.depthMin = depths[0];
                        route.depthMax = depths[1];
                    }
                    kit::rowTip("How far at its lowest, and how far at its highest");
                }
            };
            const int across = inside >= 840.0f ? 3 : inside >= 560.0f ? 2 : 1;
            static constexpr float kShares[] = {1.0f, 1.0f, 1.0f};
            if (across == 1) {
                how();
                time();
                range();
            } else if (kit::beginColumns("parts", std::span(kShares, static_cast<std::size_t>(across)))) {
                how();
                if (across == 3) {
                    kit::nextColumn();
                }
                if (across == 2) {
                    range();
                    kit::nextColumn();
                    time();
                } else {
                    time();
                    kit::nextColumn();
                    range();
                }
                kit::endColumns();
            }
        }
        kit::endCard();
        ImGui::PopID();
        routeRowHeights_[i] = std::max(1.0f, ImGui::GetCursorPosY() - rowTop - rowSpacing);
    }
    if (copyIndex >= 0) {
        std::vector<ModRoute> before = routes;
        const std::size_t at = static_cast<std::size_t>(copyIndex);
        ModRoute twin = twinOf(routes[at]);
        routes.insert(routes.begin() + static_cast<std::ptrdiff_t>(at) + 1, std::move(twin));
        routeRowHeights_.clear();
        engine.rebind();
        recordStructural("Copy route " + routeTitle(routes[at]), std::move(before));
    }
    if (removeIndex >= 0) {
        std::vector<ModRoute> before = routes;
        const std::string title = routeTitle(routes[static_cast<std::size_t>(removeIndex)]);
        routes.erase(routes.begin() + removeIndex);
        routeRowHeights_.clear(); // the rows below moved up: measure them again
        engine.rebind();
        recordStructural("Remove route " + title, std::move(before));
    }
    // The widgets above changed routes in place: a finished drag, click or choice is one history entry.
    const bool stillHere = gui.ActiveId != 0 && ofList(gui.ActiveIdWindow);
    if (auto edit = routeEdits_.end(routes, ImGui::IsMouseDown(ImGuiMouseButton_Left) || stillHere)) {
        if (edits != nullptr) {
            edits->history().push(routeEditCommand(std::move(edit->label), std::move(edit->before), std::move(edit->after),
                                                   engine.timeline()));
        }
    }
}

void ControlPanel::drawSourcesTab(app::Engine& engine) {
    static const char* const kinds[] = {"lfo", "envelope", "noise", "random", "timeline", "macro"};
    static const char* const kindWords[] = {"Wave", "Envelope", "Noise", "Random", "Timeline", "Macro"};
    static const char* const shapes[] = {"Sine", "Triangle", "Saw", "Square", "Steps"};
    static const char* const modes[] = {"A curve", "A hit each"};
    const auto wordFor = [&](const std::string& kind) {
        for (std::size_t i = 0; i < std::size(kinds); ++i) {
            if (kind == kinds[i]) {
                return std::string(kindWords[i]);
            }
        }
        return kit::readableLabel(kind, kind);
    };
    if (kit::beginCard({.id = "new-source", .folds = false})) {
        ImGui::SetNextItemWidth(kit::comboWidth(kindWords));
        kit::combo("##kind", &newSourceKind_, kindWords, static_cast<int>(std::size(kindWords)));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(std::clamp(ImGui::GetContentRegionAvail().x - kit::buttonSize("Add source").x - 8.0f, 80.0f, 240.0f));
        ImGui::InputTextWithHint("##name", "Name", newSourceName_, sizeof(newSourceName_));
        ImGui::SameLine();
        if (kit::button("Add source")) {
            engine.addSource(kinds[newSourceKind_], newSourceName_[0] ? newSourceName_ : "source");
        }
    }
    kit::endCard();
    auto& bus = engine.signals();
    std::string removeKind;
    std::string removeName;
    bool reattach = false;
    for (const auto& source : engine.sources().sources()) {
        ImGui::PushID(source.get());
        const std::string header = source->kind() + " " + source->name();
        if (kit::beginCard({.id = header.c_str(), .title = source->name(), .state = {.text = wordFor(source->kind())}})) {
            for (const auto& out : source->outputs()) {
                if (auto id = bus.find(out)) {
                    const float value = bus.value(*id);
                    (void)kit::fieldRow(out);
                    kit::meter(std::clamp(value, 0.0f, 1.0f), fmt::format("{:.2f}", value));
                }
            }
            if (source->kind() == "lfo") {
                auto* lfo = dynamic_cast<signals::LfoSource*>(source.get());
                int shape = static_cast<int>(lfo->shape());
                if (pickRow("Shape", &shape, shapes)) {
                    lfo->setShape(static_cast<signals::LfoShape>(shape));
                }
            }
            if (source->kind() == "timeline") {
                // ADR-900: a timeline's keys are a curve, or each positive key is a hit -- a one-frame
                // event an envelope source can be triggered by and no frame rate can miss.
                auto* timeline = dynamic_cast<signals::TimelineSource*>(source.get());
                int mode = static_cast<int>(timeline->mode());
                if (pickRow("Its keys are", &mode, modes)) {
                    timeline->setMode(static_cast<signals::TimelineMode>(mode));
                    reattach = true; // the bus learns the output is (or is no longer) an event
                }
                kit::textRow("Keys", std::to_string(timeline->keys().size()));
            }
            const std::string prefix = source->parameterPrefix();
            for (params::IParameter* p : engine.params().ordered()) {
                if (p->path().starts_with(prefix) && p->flags().exposed) {
                    ImGui::PushID(p->path().c_str());
                    drawParameterValue(engine, *p, p->path().substr(prefix.size()).c_str());
                    ImGui::PopID();
                }
            }
            if (kit::button("Remove", {.icon = kit::icon::kTrash})) {
                removeKind = source->kind();
                removeName = source->name();
            }
        }
        kit::endCard();
        ImGui::PopID();
    }
    if (reattach) {
        engine.sources().attach(bus, engine.params());
        engine.rebind();
    }
    if (!removeName.empty()) {
        engine.removeSource(removeKind, removeName);
    }
}

void ControlPanel::drawPresetsTab(app::Engine& engine) {
    if (kit::beginCard({.id = "new-preset", .folds = false})) {
        ImGui::SetNextItemWidth(std::clamp(ImGui::GetContentRegionAvail().x - kit::buttonSize("Keep as it is now").x - 8.0f, 80.0f, 280.0f));
        ImGui::InputTextWithHint("##preset", "Name", presetName_, sizeof(presetName_));
        ImGui::SameLine();
        if (kit::button("Keep as it is now", {.tooltip = "Keeps every value as it is now. A preset of that name is replaced."})) {
            engine.storePreset(presetName_[0] ? presetName_ : "preset");
        }
    }
    kit::endCard();
    auto& bank = engine.presets();
    std::string removeName;
    std::vector<const char*> names;
    for (const auto& preset : bank.presets()) {
        names.push_back(preset.name.c_str());
    }
    if (kit::beginCard({.id = "Presets", .title = "Presets", .state = {.text = names.empty() ? "None" : std::to_string(names.size())}})) {
        if (names.empty()) {
            kit::muted("None kept yet");
        }
        bool first = true;
        for (const auto& preset : bank.presets()) {
            const kit::RowMark marks[] = {{.id = "Recall", .glyph = kit::icon::kPlay, .tooltip = "Go to it"},
                                          {.id = "Remove", .glyph = kit::icon::kTrash, .tooltip = "Remove"}};
            const int pressed = kit::listRow(preset.name.c_str(), {.name = preset.name, .detail = fmt::format("{} values", preset.values.size()), .first = first}, marks);
            if (pressed == 0 && !engine.recallPreset(preset.name)) {
                setStatus("There is no preset called " + preset.name + ".");
            }
            if (pressed == 1) {
                removeName = preset.name;
            }
            first = false;
        }
    }
    kit::endCard();
    if (names.size() >= 2) {
        if (kit::beginCard({.id = "Between two", .title = "Between two"})) {
            morphA_ = std::clamp(morphA_, 0, static_cast<int>(names.size()) - 1);
            morphB_ = std::clamp(morphB_, 0, static_cast<int>(names.size()) - 1);
            (void)kit::fieldRow("From");
            kit::combo("##A", &morphA_, names.data(), static_cast<int>(names.size()));
            (void)kit::fieldRow("To");
            kit::combo("##B", &morphB_, names.data(), static_cast<int>(names.size()));
            if (kit::sliderRow("Between", &morphT_, 0.0f, 1.0f)) {
                engine.morphPresets(names[static_cast<std::size_t>(morphA_)], names[static_cast<std::size_t>(morphB_)], morphT_);
            }
        }
        kit::endCard();
    }
    if (!removeName.empty()) {
        bank.remove(removeName);
    }
}

namespace {

const char* stageWord(shaders::LayerStage stage) {
    switch (stage) {
    case shaders::LayerStage::Background: return "Background";
    case shaders::LayerStage::Post: return "After-effect";
    case shaders::LayerStage::Late: return "After-effect, last";
    case shaders::LayerStage::Surface: return "On a surface";
    case shaders::LayerStage::Over: return "On top";
    }
    return "";
}

} // namespace

void ControlPanel::drawShadersTab(app::Engine& engine) {
    if (kit::button("Add background...", {.icon = kit::icon::kAdd}) && onOpenShader) {
        onOpenShader();
    }
    ImGui::SameLine();
    if (kit::button("Add after-effect...", {.icon = kit::icon::kAdd}) && onOpenPostShader) {
        onOpenPostShader();
    }
    auto& layers = engine.shaderLayers();
    std::uint32_t removeId = 0;
    std::uint32_t moveId = 0;
    int moveDelta = 0;
    std::uint32_t reloadId = 0;
    const std::size_t reloads = engine.shaderLayers().reloadsThisSession();
    if (kit::beginCard({.id = "Shaders", .title = "Shaders", .state = {.text = reloads > 0 ? fmt::format("Read again {} time{}", reloads, reloads == 1 ? "" : "s") : std::to_string(layers.size())}})) {
        if (layers.size() == 0) {
            kit::muted("None");
        }
        std::size_t n = 0;
        for (const auto& layer : layers.layers()) {
            ImGui::PushID(static_cast<int>(layer->id));
            const std::size_t inputs = layer->parsed.description.inputs.size();
            const std::size_t passes = layer->parsed.description.passes.size();
            const std::string what = fmt::format("{}, {} input{}{}", stageWord(layer->stage), inputs, inputs == 1 ? "" : "s",
                                                 passes > 1 ? fmt::format(", {} passes", passes) : "");
            const kit::RowMark marks[] = {
                {.id = "Up", .glyph = kit::icon::kUp, .tooltip = "Earlier", .gate = n > 0 ? session::Gate::ok() : off("It is the first.")},
                {.id = "Down", .glyph = kit::icon::kDown, .tooltip = "Later", .gate = n + 1 < layers.size() ? session::Gate::ok() : off("It is the last.")},
                {.id = "Read again", .glyph = kit::icon::kAgain, .tooltip = "Read the file again"},
                {.id = "Remove", .glyph = kit::icon::kTrash, .tooltip = "Remove"},
            };
            const std::string path = layer->path.string();
            switch (kit::listRow("shader", {.name = layer->name, .detail = what, .first = n == 0, .tooltip = path.c_str(), .ticked = &layer->enabled}, marks)) {
            case 0: moveId = layer->id; moveDelta = -1; break;
            case 1: moveId = layer->id; moveDelta = 1; break;
            case 2: reloadId = layer->id; break;
            case 3: removeId = layer->id; break;
            default: break;
            }
            std::string error = layer->parseError;
            if (error.empty() && shaderErrorFor) {
                error = shaderErrorFor(layer->id);
            }
            if (!error.empty()) {
                kit::cardNote(kit::Tone::Bad, error);
            }
            ImGui::PopID();
            ++n;
        }
    }
    kit::endCard();
    // Each shader's own inputs are values like any other.
    std::vector<params::IParameter*> inputs;
    for (params::IParameter* p : engine.params().ordered()) {
        if (p->path().starts_with("shader/") && p->flags().exposed) {
            inputs.push_back(p);
        }
    }
    if (!inputs.empty()) {
        if (kit::beginCard({.id = "Inputs", .title = "Inputs", .state = {.text = std::to_string(inputs.size())}})) {
            for (params::IParameter* p : inputs) {
                ImGui::PushID(p->path().c_str());
                drawParameterValue(engine, *p, p->path().substr(7).c_str());
                ImGui::PopID();
            }
        }
        kit::endCard();
    }
    if (removeId != 0) {
        engine.removeShaderLayer(removeId);
    }
    if (moveId != 0) {
        layers.move(moveId, moveDelta);
    }
    if (reloadId != 0) {
        (void)layers.reload(reloadId);
    }
}

void ControlPanel::drawSceneTab(app::Engine& engine) {
    auto* comp = engine.composition();
    if (kit::beginCard({.id = "Scene", .title = "Scene", .state = {.text = comp != nullptr ? comp->name() : engine.controller().name()}})) {
        if (comp == nullptr) {
            kit::textRow("Objects", "It can't hold any", kit::Tone::Muted);
            if (kit::button("New scene", {.tooltip = "An empty one that objects can be added to"})) {
                engine.newComposition();
            }
        } else {
            kit::textRow("Objects", std::to_string(comp->nodeCount()));
            kit::textRow("Reaches", fmt::format("{:.2f} m from the middle", comp->boundsRadius()));
            if (!engine.compositionPath().empty()) {
                kit::textRow("File", engine.compositionPath().string());
            }
        }
    }
    kit::endCard();
    if (kit::beginCard({.id = "New object", .title = "New object"})) {
        static const char* const kinds[] = {"Model", "Orb", "Grid", "Particles", "Another scene", "Made by rules", "Field", "Path", "Blended shape"};
        (void)pickRow("Kind", &newNodeKind_, kinds);
        (void)kit::fieldRow("Name");
        ImGui::InputText("##nodename", nodeName_, sizeof(nodeName_));
        const auto kind = static_cast<scene::NodeKind>(newNodeKind_);
        if (kind == scene::NodeKind::Gltf) {
            if (kit::button("Add a model...") && onAddGltfNode) {
                onAddGltfNode();
            }
        } else if (kind == scene::NodeKind::Scene) {
            if (kit::button("Add a scene...") && onAddSceneNode) {
                onAddSceneNode();
            }
        } else if (kit::button("Add object")) {
            scene::CompositionNode node;
            node.name = nodeName_[0] ? nodeName_ : "node";
            node.kind = kind;
            addNodeByHand(engine, std::move(node));
        }
    }
    kit::endCard();
    comp = engine.composition(); // adding one makes a scene that can hold it
    if (comp == nullptr) {
        return;
    }
    std::string removeName;
    if (kit::beginCard({.id = "Objects", .title = "Objects", .state = {.text = std::to_string(comp->nodeCount())}})) {
        const auto& nodes = comp->nodes();
        ImGuiListClipper clip;
        clip.Begin(static_cast<int>(nodes.size()), kit::metrics().listRow);
        while (clip.Step()) {
            for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
                const auto& node = nodes[static_cast<std::size_t>(i)];
                const kit::RowMark remove[] = {{.id = "Remove", .glyph = kit::icon::kTrash, .tooltip = "Remove"}};
                const std::string what = scene::nodeKindName(node->kind) + (node->asset.empty() ? std::string() : ", " + node->asset.filename().string());
                if (kit::listRow(node->name.c_str(), {.name = node->name, .detail = what, .first = i == 0, .icon = kit::icon::kBox}, remove) == 0) {
                    removeName = node->name;
                }
            }
        }
    }
    kit::endCard();
    if (!removeName.empty()) {
        editor.history().push(measuredEdit(engine, "Delete " + removeName, [&] { engine.removeNode(removeName); }));
        editor.reconcile(engine);
    }
}

void ControlPanel::drawTimelineTab(app::Engine& engine) {
    using namespace params;
    auto& timeline = engine.timeline();
    const auto& now = engine.timelineClock();
    static const char* const interps[] = {"Step", "Straight", "Smooth", "Slow start", "Slow end", "Slow at both ends", "Curve"};
    static const char* const bases[] = {"Seconds", "Beats"};
    static const char* const modes[] = {"Replace", "Add", "Multiply"};
    constexpr int kInterps = static_cast<int>(std::size(interps));

    if (kit::beginCard({.id = "Timeline", .title = "Timeline", .state = {.text = fmt::format("{}, beat {:.1f}", clock(now.seconds), now.beats)}})) {
        kit::checkRow("On", &timeline.enabled, "Its keys and cues move the values");
        if (const auto cue = engine.cueState(); cue.index >= 0 && static_cast<std::size_t>(cue.index) < timeline.cues().size()) {
            (void)kit::fieldRow("Cue");
            kit::meter(cue.progress, fmt::format("{:.0f}%", cue.progress * 100.0f));
            kit::rowTip(timeline.cues()[static_cast<std::size_t>(cue.index)].name.c_str());
        }
        // ---- a key for a value at the current time ----
        (void)kit::fieldRow("Value");
        keyPicker_.field("##keytarget", engine, keyTarget_);
        (void)pickRow("Goes there", &keyInterp_, interps);
        (void)pickRow("Counted in", &keyBase_, bases);
        if (kit::button("Add key", {.icon = kit::icon::kAdd}, engine.params().find(keyTarget_) != nullptr ? session::Gate::ok() : off("Choose a value first."))) {
            engine.recordKey(keyTarget_, -1, static_cast<KeyInterp>(keyInterp_), static_cast<TimeBase>(keyBase_));
        }
    }
    kit::endCard();

    // ---- tracks ----
    int removeTrack = -1;
    auto& tracks = timeline.tracks();
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        auto& track = tracks[i];
        ImGui::PushID(static_cast<int>(i));
        kit::Heading state{.text = fmt::format("{} key{}{}", track.keys.size(), track.keys.size() == 1 ? "" : "s", track.enabled ? "" : ", off"), .tooltip = track.target};
        if (track.param == nullptr) {
            state = {.text = "Not in this project", .tone = kit::Tone::Warning, .tooltip = track.target};
        }
        if (kit::beginCard({.id = "track", .title = inWords(track.target), .state = state, .startsOpen = false})) {
            kit::checkRow("On", &track.enabled);
            int mode = static_cast<int>(track.mode);
            if (pickRow("Does", &mode, modes)) {
                track.mode = static_cast<TrackMode>(mode);
            }
            kit::textRow("Counted in", track.timeBase == TimeBase::Beats ? "Beats" : "Seconds");
            (void)kit::fieldRow("Again after");
            auto loop = static_cast<float>(track.loopLength);
            if (kit::number("##loop", &loop, 0.0f, 3600.0f, "%.2f", 90.0f, 0.1f)) {
                track.loopLength = static_cast<double>(std::max(0.0f, loop));
            }
            kit::rowTip("0: it plays once");
            // Curve preview over the key span (component 0).
            const kit::PlotLook look;
            if (!track.keys.empty() && ImPlot::BeginPlot("##curve", ImVec2(-1, 110), ImPlotFlags_NoLegend | ImPlotFlags_NoMenus)) {
                const double t0 = track.firstKeyTime();
                const double t1 = std::max(track.lastKeyTime(), t0 + 1e-3);
                const double span = track.loopLength > 0.0 ? std::max(track.loopLength, t1 - t0) : (t1 - t0);
                constexpr int kSamples = 128;
                plotX_.resize(kSamples);
                std::vector<float> ys(kSamples);
                for (int k = 0; k < kSamples; ++k) {
                    const double t = t0 + span * k / (kSamples - 1);
                    plotX_[static_cast<std::size_t>(k)] = static_cast<float>(t);
                    ys[static_cast<std::size_t>(k)] = track.evaluate(t)[0];
                }
                ImPlot::SetupAxes(nullptr, nullptr, ImPlotAxisFlags_NoDecorations, ImPlotAxisFlags_AutoFit);
                ImPlot::SetupAxisLimits(ImAxis_X1, t0, t0 + span, ImPlotCond_Always);
                ImPlot::PlotLine("value", plotX_.data(), ys.data(), kSamples);
                const double nowX[1] = {track.localTime(now.at(track.timeBase))};
                ImPlot::PlotInfLines("now", nowX, 1);
                // Curve editor: every key (component 0) is a draggable point; time re-sorts on
                // release so the curve stays a function of time while dragging.
                bool dragging = false;
                const ImVec4 point = ImGui::ColorConvertU32ToFloat4(palette().accent);
                for (std::size_t k = 0; k < track.keys.size(); ++k) {
                    auto& key = track.keys[k];
                    double kx = key.time;
                    double ky = static_cast<double>(key.value[0]);
                    bool held = false;
                    if (ImPlot::DragPoint(static_cast<int>(k), &kx, &ky, point, 6.0f, ImPlotDragToolFlags_None, nullptr, nullptr, &held)) {
                        key.time = std::max(0.0, kx);
                        key.value[0] = static_cast<float>(ky);
                    }
                    dragging = dragging || held;
                }
                if (!dragging && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    track.sortKeys();
                }
                ImPlot::EndPlot();
            }
            int removeKey = -1;
            bool resort = false;
            const int parts = static_cast<int>(std::min<std::size_t>(track.keyedComponents(), 4));
            for (std::size_t k = 0; k < track.keys.size(); ++k) {
                auto& key = track.keys[k];
                ImGui::PushID(static_cast<int>(k));
                const float room = ImGui::GetContentRegionAvail().x - kit::metrics().valueAction - 3.0f * 8.0f;
                auto t = static_cast<float>(key.time);
                if (kit::number("##t", &t, 0.0f, 36000.0f, "%.2f", room * 0.22f, 0.01f)) {
                    key.time = static_cast<double>(std::max(0.0f, t));
                    resort = true;
                }
                ImGui::SameLine(0.0f, 8.0f);
                ImGui::SetNextItemWidth(room * 0.44f);
                kit::numbers("##v", key.value.data(), parts, -1.0e6f, 1.0e6f, "%.3f", 0.01f);
                ImGui::SameLine(0.0f, 8.0f);
                ImGui::SetNextItemWidth(room * 0.34f);
                int interp = static_cast<int>(key.interp);
                if (kit::combo("##i", &interp, interps, kInterps)) {
                    key.interp = static_cast<KeyInterp>(interp);
                }
                ImGui::SameLine(0.0f, 8.0f);
                if (kit::iconButton("Remove key", kit::icon::kTrash, "Remove this key")) {
                    removeKey = static_cast<int>(k);
                }
                ImGui::PopID();
            }
            if (removeKey >= 0) {
                track.keys.erase(track.keys.begin() + removeKey);
            }
            if (resort && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                track.sortKeys();
            }
            if (kit::button("Remove all its keys", {.icon = kit::icon::kTrash})) {
                removeTrack = static_cast<int>(i);
            }
        }
        kit::endCard();
        ImGui::PopID();
    }
    if (removeTrack >= 0) {
        timeline.removeTrack(static_cast<std::size_t>(removeTrack));
    }

    // ---- cues ----
    auto& cues = timeline.cues();
    if (!kit::beginCard({.id = "Cues", .title = "Cues", .state = {.text = cues.empty() ? "None" : std::to_string(cues.size())}})) {
        kit::endCard();
        return;
    }
    int removeCue = -1;
    for (std::size_t i = 0; i < cues.size(); ++i) {
        auto& cue = cues[i];
        ImGui::PushID(static_cast<int>(i));
        auto t = static_cast<float>(cue.time);
        if (kit::number("##ct", &t, 0.0f, 36000.0f, cue.timeBase == TimeBase::Beats ? "%.2f beats" : "%.2f s", 96.0f, 0.01f)) {
            cue.time = static_cast<double>(std::max(0.0f, t));
        }
        ImGui::SameLine(0.0f, 10.0f);
        ImGui::AlignTextToFramePadding();
        const std::string goes = cue.preset.empty() ? std::string("Only a mark") : fmt::format("{}, over {:.2f} s", cue.preset, cue.morphSeconds);
        const float room = ImGui::GetContentRegionAvail().x - kit::metrics().valueAction - 8.0f;
        const auto measure = [](std::string_view s) { return ImGui::CalcTextSize(s.data(), s.data() + s.size()).x; };
        ImGui::TextUnformatted(kit::ellipsize(cue.name, room * 0.45f, measure).c_str());
        ImGui::SameLine(0.0f, 10.0f);
        kit::muted(kit::ellipsize(goes, std::max(20.0f, ImGui::GetContentRegionAvail().x - kit::metrics().valueAction - 8.0f), measure));
        kit::sameLineRight(kit::metrics().valueAction);
        if (kit::iconButton("Remove cue", kit::icon::kTrash, "Remove this cue")) {
            removeCue = static_cast<int>(i);
        }
        ImGui::PopID();
    }
    if (removeCue >= 0) {
        timeline.removeCue(static_cast<std::size_t>(removeCue));
    } else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        timeline.sortCues();
    }
    if (kit::cardPart("New cue", "New cue", {}, true)) {
        std::vector<const char*> presetNames;
        presetNames.push_back("None, only a mark");
        for (const auto& preset : engine.presets().presets()) {
            presetNames.push_back(preset.name.c_str());
        }
        cuePreset_ = std::clamp(cuePreset_, 0, static_cast<int>(presetNames.size()) - 1);
        (void)kit::fieldRow("Name");
        ImGui::InputText("##cuename", cueName_, sizeof(cueName_));
        (void)kit::fieldRow("Goes to");
        kit::combo("##cuepreset", &cuePreset_, presetNames.data(), static_cast<int>(presetNames.size()));
        (void)kit::fieldRow("Over");
        kit::number("##morph", &cueMorph_, 0.0f, 60.0f, "%.2f s", 90.0f, 0.05f);
        if (kit::button("Add cue here", {.icon = kit::icon::kAdd, .tooltip = "At the playhead"})) {
            Cue cue;
            cue.time = now.seconds;
            cue.name = cueName_[0] ? cueName_ : "cue";
            cue.preset = cuePreset_ > 0 ? presetNames[static_cast<std::size_t>(cuePreset_)] : "";
            cue.morphSeconds = static_cast<double>(cueMorph_);
            timeline.addCue(std::move(cue));
        }
    }
    kit::endCard();
}

void ControlPanel::drawControlTab(app::Engine& engine) {
    auto& hub = engine.control();
    auto& map = hub.map();
    const auto status = hub.status();
    bool ioChanged = false;
    // A name typed in a field counts when Return is pressed.
    const auto typed = [](const char* id, std::string& text) {
        char buffer[128];
        std::snprintf(buffer, sizeof(buffer), "%s", text.c_str());
        if (ImGui::InputText(id, buffer, sizeof(buffer), ImGuiInputTextFlags_EnterReturnsTrue) || ImGui::IsItemDeactivatedAfterEdit()) {
            text = buffer;
            return true;
        }
        return false;
    };
    const auto port = [](const char* id, std::uint16_t& at) {
        int n = at;
        if (ImGui::InputInt(id, &n, 0, 0, ImGuiInputTextFlags_EnterReturnsTrue)) {
            at = static_cast<std::uint16_t>(std::clamp(n, 0, 65535));
            return true;
        }
        return false;
    };

    const auto oscIn = [&] {
        kit::Heading state{.text = "Off"};
        if (status.oscOpen) {
            // ADR-2133: said in the warning colour when other machines can reach it.
            state = {.text = fmt::format("Port {}", status.oscPort), .tone = status.oscExposed ? kit::Tone::Warning : kit::Tone::Muted, .dot = 1,
                     .tooltip = fmt::format("Listening on {}:{}{}", status.oscBind, status.oscPort, status.oscExposed ? ", which other machines can reach" : "")};
        } else if (!status.oscError.empty()) {
            state = {.text = "Problem", .tone = kit::Tone::Warning, .tooltip = status.oscError};
        } else if (map.oscEnabled) {
            state = {.text = hub.liveOsc() ? "Closed" : "Off for now", .tone = kit::Tone::Warning};
        }
        if (kit::beginCard({.id = "OSC in", .title = "OSC in", .state = state})) {
            ioChanged |= kit::checkRow("Receive", &map.oscEnabled);
            (void)kit::fieldRow("Port", 90.0f);
            ioChanged |= port("##port", map.oscPort);
            (void)kit::fieldRow("Starts with");
            (void)typed("##prefix", map.oscPrefix);
            const std::string names = fmt::format("{0}/param/<value>, {0}/signal/<name>, {0}/pulse/<name>, {0}/preset/recall and {0}/transport/play work without learning them",
                                                  map.oscPrefix);
            kit::checkRow("Direct names", &map.directOsc, names.c_str());
            if (status.oscOpen) {
                kit::textRow("Came in", fmt::format("{} message{}{}", status.osc.messages, status.osc.messages == 1 ? "" : "s",
                                                    status.osc.errors > 0 ? fmt::format(", {} not understood", status.osc.errors) : ""));
            }
            if (!status.oscError.empty()) {
                kit::cardNote(kit::Tone::Warning, status.oscError);
            }
        }
        kit::endCard();
    };
    const auto midiIn = [&] {
        kit::Heading state{.text = "Off"};
        if (status.midiOpen) {
            state = {.text = fmt::format("{} input{}", status.midiSources.size(), status.midiSources.size() == 1 ? "" : "s"), .dot = 1};
        } else if (map.midiEnabled || !status.midiError.empty()) {
            state = {.text = status.midiError.empty() ? "Closed" : "Problem", .tone = kit::Tone::Warning, .tooltip = status.midiError};
        }
        if (kit::beginCard({.id = "MIDI", .title = "MIDI", .state = state})) {
            ioChanged |= kit::checkRow("Receive", &map.midiEnabled);
            (void)kit::fieldRow("Only from");
            if (typed("##filter", map.midiFilter)) {
                ioChanged = true;
                if (onLiveMidiInput) {
                    onLiveMidiInput(map.midiFilter); // ADR-3419: going live opens the saved choice
                }
            }
            kit::rowTip("Inputs with this in their name. Empty: all of them.");
            if (status.midiOpen) {
                kit::textRow("Came in", fmt::format("{} message{}", status.midi.messages, status.midi.messages == 1 ? "" : "s"));
            }
            // ADR-1700: MIDI is learned, listed and edited in the MIDI panel, which keeps the scene's defaults apart from
            // the performer's own. This page keeps OSC's.
            kit::textRow("Controls", fmt::format("{} the scene's, {} yours, {} the rig's", map.midi.size(), map.midiUser.size(), map.midiRig.size()));
            kit::textRow("Messages", fmt::format("{} moved something, {} nothing", status.applied, status.unmatched));
            if (kit::button("Open MIDI")) {
                if (bool* open = layout_.slot("MIDI"); open != nullptr) {
                    *open = true;
                    ImGui::SetWindowFocus("MIDI");
                }
            }
        }
        kit::endCard();
    };
    const auto tempo = [&] {
        const auto [source, bpm] = engine.resolvedTempo();
        (void)source;
        if (kit::beginCard({.id = "Tempo", .title = "Tempo", .state = {.text = fmt::format("{:.1f} bpm", bpm)}})) {
            drawTempoSource(engine, status.clockMessages); // ADR-3359
        }
        kit::endCard();
    };
    const auto oscOut = [&] {
        kit::Heading state{.text = "Off"};
        if (status.feedbackOpen) {
            state = {.text = fmt::format("Sent {}", status.feedbackSent), .dot = 1};
        } else if (!status.feedbackError.empty()) {
            state = {.text = "Problem", .tone = kit::Tone::Warning, .tooltip = status.feedbackError};
        }
        if (kit::beginCard({.id = "OSC out", .title = "OSC out", .state = state})) {
            ioChanged |= kit::checkRow("Send", &map.feedbackEnabled, "Sends each value back to the control that moves it");
            (void)kit::fieldRow("To");
            const float room = ImGui::CalcItemWidth();
            ImGui::SetNextItemWidth(room - 80.0f);
            ioChanged |= typed("##host", map.feedbackHost);
            ImGui::SameLine(0.0f, 8.0f);
            ImGui::SetNextItemWidth(72.0f);
            ioChanged |= port("##host-port", map.feedbackPort);
            if (!status.feedbackError.empty()) {
                kit::cardNote(kit::Tone::Warning, status.feedbackError);
            }
        }
        kit::endCard();
    };
    const auto learn = [&] {
        const auto& last = hub.lastOsc();
        if (kit::beginCard({.id = "Learn an OSC control", .title = "Learn an OSC control", .state = {.text = last ? last->address : "Nothing yet"}})) {
            kit::textRow("Came last", !last ? "Nothing yet"
                                      : last->hasNumber(0) ? fmt::format("{}, {:.3f}", last->address, last->number(0))
                                                           : last->address,
                         last ? kit::Tone::Plain : kit::Tone::Muted);
            (void)kit::fieldRow("Name");
            ImGui::InputText("##signal", learnSignal_, sizeof(learnSignal_));
            (void)kit::fieldRow("Moves");
            learnPicker_.field("##learntarget", engine, learnTarget_, "Nothing, only a signal");
            kit::checkRow("A hit", &learnAsEvent_, "It is a moment, not a level");
            if (kit::button("Use the last one", {}, last ? session::Gate::ok() : off("No OSC message has come in yet.")) &&
                !hub.bindLastOsc(learnSignal_, learnTarget_, learnAsEvent_)) {
                setStatus("No OSC message has come in yet.");
            }
        }
        kit::endCard();
    };
    const auto controls = [&] {
        int removeOsc = -1;
        if (kit::beginCard({.id = "OSC controls", .title = "OSC controls", .state = {.text = map.osc.empty() ? "None" : std::to_string(map.osc.size())}})) {
            if (map.osc.empty()) {
                kit::muted("None");
            }
            for (std::size_t i = 0; i < map.osc.size(); ++i) {
                auto& b = map.osc[i];
                ImGui::PushID(static_cast<int>(i));
                const kit::RowMark remove{.id = "Remove", .glyph = kit::icon::kTrash, .tooltip = "Remove"};
                bool removed = false;
                const std::string moves = b.target.parameter.empty() ? b.target.signal : inWords(b.target.parameter);
                if (kit::cardPart("control", b.address.empty() ? "No address" : b.address, {.text = moves, .tooltip = b.target.parameter}, false, &remove, &removed)) {
                    char addr[128];
                    std::snprintf(addr, sizeof(addr), "%s", b.address.c_str());
                    (void)kit::fieldRow("Address");
                    if (ImGui::InputText("##address", addr, sizeof(addr))) {
                        b.address = addr;
                    }
                    (void)kit::fieldRow("Which number", 60.0f);
                    int n = b.argIndex + 1;
                    if (ImGui::InputInt("##arg", &n, 0, 0)) {
                        b.argIndex = std::clamp(n - 1, 0, 15);
                    }
                    kit::rowTip("When a message holds more than one");
                    kit::checkRow("A hit", &b.event, "It is a moment, not a level");
                    float in[2] = {b.inMin, b.inMax};
                    (void)kit::fieldRow("Comes in as");
                    if (kit::numbers("##in", in, 2, -1.0e6f, 1.0e6f, "%.2f", 0.5f)) {
                        b.inMin = in[0];
                        b.inMax = in[1];
                    }
                    kit::rowTip("What the control sends at its lowest and at its highest");
                    char sig[64];
                    std::snprintf(sig, sizeof(sig), "%s", b.target.signal.c_str());
                    (void)kit::fieldRow("Signal");
                    if (ImGui::InputText("##signal", sig, sizeof(sig))) {
                        b.target.signal = sig;
                    }
                    (void)kit::fieldRow("Moves");
                    bindingPicker_.field("##moves", engine, b.target.parameter, "Nothing, only a signal");
                    if (!b.target.parameter.empty()) {
                        float range[2] = {b.target.min, b.target.max};
                        (void)kit::fieldRow("From, to");
                        if (kit::numbers("##range", range, 2, -1.0e6f, 1.0e6f, "%.2f", 0.01f)) {
                            b.target.min = range[0];
                            b.target.max = range[1];
                        }
                        static const char* const parts[] = {"All", "1", "2", "3", "4"};
                        int part = std::clamp(b.target.component, -1, 3) + 1;
                        if (pickRow("Part", &part, parts, "Which number of a value that has more than one")) {
                            b.target.component = part - 1;
                        }
                    }
                }
                if (removed) {
                    removeOsc = static_cast<int>(i);
                }
                ImGui::PopID();
            }
        }
        kit::endCard();
        if (removeOsc >= 0) {
            map.osc.erase(map.osc.begin() + removeOsc);
        }
    };

    const int across = std::min(3, kit::columnsFor(ImGui::GetContentRegionAvail().x));
    static constexpr float kShares[] = {1.0f, 1.0f, 1.0f};
    if (kit::beginColumns("control", std::span(kShares, static_cast<std::size_t>(across)))) {
        oscIn();
        if (across == 2) { // OSC beside the rest, so that both columns are about as long
            oscOut();
            learn();
        }
        if (across > 1) {
            kit::nextColumn();
        }
        midiIn();
        tempo();
        if (across > 2) {
            kit::nextColumn();
        }
        if (across != 2) {
            oscOut();
            learn();
        }
        kit::endColumns();
    }
    controls();
    if (ioChanged) {
        hub.applyIo();
    }
}

} // namespace avgen::ui
