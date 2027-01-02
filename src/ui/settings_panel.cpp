#include "ui/settings_panel.hpp"

#include "app/claude_accounts.hpp"
#include "app/gemini_account.hpp"
#include "app/interactive_resolution.hpp"
#include "core/american.hpp"
#include "app/settings.hpp"
#include "footage/reader.hpp"
#include "ui/claude_notice.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/kit_logic.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/settings_parts.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <filesystem>

namespace avgen::ui {

namespace settings_parts {

void room(std::string& buffer, std::size_t size) {
    if (buffer.size() < size) {
        buffer.resize(size, '\0');
    }
}

std::string typed(const std::string& buffer) {
    const std::string t(buffer.c_str());
    const auto from = t.find_first_not_of(" \t\r\n");
    return from == std::string::npos ? std::string{} : t.substr(from, t.find_last_not_of(" \t\r\n") - from + 1);
}

namespace {
std::string homeFolder() {
    const char* home = std::getenv("HOME");
    if (home == nullptr || home[0] != '/') {
        return {};
    }
    std::string h = std::filesystem::path(home).lexically_normal().string();
    while (h.size() > 1 && h.back() == '/') {
        h.pop_back();
    }
    return h;
}
} // namespace

std::string shortPath(std::string_view path) {
    const std::string home = homeFolder();
    if (!home.empty() && path == home) {
        return "~";
    }
    return !home.empty() && path.size() > home.size() && path.starts_with(home) && path[home.size()] == '/'
               ? "~" + std::string(path.substr(home.size()))
               : std::string(path);
}

std::string fullPath(std::string_view path) {
    const std::string home = homeFolder();
    return !home.empty() && (path == "~" || path.starts_with("~/")) ? home + std::string(path.substr(1)) : std::string(path);
}

std::string pathProblem(const std::string& path) {
    return path.empty() || path.front() == '/' ? std::string{} : std::string("A path must start with / (the full path), or be empty.");
}

void say(std::string_view text, ImU32 colour, float width) {
    const float most = std::max(1.0f, width > 0.0f ? width : ImGui::GetContentRegionAvail().x);
    const auto measure = [](std::string_view t) { return ImGui::CalcTextSize(t.data(), t.data() + t.size()).x; };
    const std::string whole(text);
    const std::string shown = kit::ellipsize(text, most, measure);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetFrameHeight();
    const ImRect box(at, ImVec2(at.x + std::max(1.0f, measure(shown)), at.y + h));
    const ImGuiID id = ImGui::GetID(whole.c_str());
    ImGui::ItemSize(box, ImGui::GetStyle().FramePadding.y);
    if (!ImGui::ItemAdd(box, id)) {
        return;
    }
    [[maybe_unused]] ImGuiContext& g = *GImGui;
    IMGUI_TEST_ENGINE_ITEM_INFO(id, whole.c_str(), g.LastItemData.StatusFlags);
    kit::textAt(ImGui::GetWindowDrawList(), at.x, at.y + h * 0.5f, shown, ImGui::GetColorU32(colour != 0 ? colour : palette().text));
    if (shown != whole && ImGui::IsItemHovered()) {
        ui::tooltip("%s", whole.c_str());
    }
}

bool sayAnd(std::string_view text, ImU32 colour, const char* button, const kit::ButtonLook& look, const session::Gate& gate) {
    const float wide = kit::buttonSize(button, look).x;
    const float right = ImGui::GetCurrentWindow()->WorkRect.Max.x;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    say(text, colour, std::max(1.0f, right - wide - ImGui::GetStyle().ItemSpacing.x - at.x));
    ImGui::SameLine();
    ImGui::SetCursorScreenPos(ImVec2(std::max(ImGui::GetCursorScreenPos().x, right - wide), at.y));
    return kit::button(button, look, gate);
}

bool fieldAnd(const char* id, const char* hint, std::string& buffer, const char* button, bool& pressed, const session::Gate& gate) {
    const float wide = kit::buttonSize(button).x;
    ImGui::SetNextItemWidth(std::max(40.0f, ImGui::GetContentRegionAvail().x - wide - ImGui::GetStyle().ItemSpacing.x));
    ImGui::InputTextWithHint(id, hint, buffer.data(), buffer.size());
    const bool done = ImGui::IsItemDeactivatedAfterEdit();
    ImGui::SameLine();
    pressed = kit::button(button, {}, gate);
    return done;
}

bool choose(const char* id, std::string& value, std::span<const std::string_view> options, std::string (*label)(std::string_view)) {
    bool changed = false;
    if (!kit::beginCombo(id, label(value))) {
        return false;
    }
    const auto row = [&](std::string_view option) {
        const bool now = value == option;
        if (ImGui::Selectable(label(option).c_str(), now) && !now) {
            value = std::string(option);
            changed = true;
        }
        if (now) {
            ImGui::SetItemDefaultFocus();
        }
    };
    if (!value.empty() && std::find(options.begin(), options.end(), value) == options.end()) {
        row(std::string(value));
    }
    for (const std::string_view option : options) {
        row(option);
    }
    ImGui::EndCombo();
    return changed;
}

void passage(std::string_view heading, std::string_view words) {
    kit::strong(heading);
    kit::muted(words, true);
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
}

} // namespace settings_parts

using namespace settings_parts;

namespace {

struct Page {
    const char* name;
    const char* icon;
};
const std::array<Page, static_cast<std::size_t>(SettingsPanel::Section::Count)> kPages{{{"General", kit::icon::kSliders},
                                                                                           {"Assistant", kit::icon::kCreate},
                                                                                           {"Agents", kit::icon::kPeople},
                                                                                           {"Folders and files", kit::icon::kFolder},
                                                                                           {"Live picture", kit::icon::kMonitor},
                                                                                           {"Art programs", kit::icon::kBox},
                                                                                           {"Filmed takes", kit::icon::kVideo},
                                                                                           {"Privacy", kit::icon::kPrivacy}}};

constexpr float kListWidth = 212.0f;
// The column of the names, and that on a narrow page.
constexpr float kNames = 172.0f;
constexpr float kNarrowNames = 152.0f;
constexpr float kNarrow = 700.0f;

std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

// The words typed in the box, in the spelling the entries have.
std::vector<std::string> askedWords(const char* text) {
    std::vector<std::string> out;
    std::string word;
    for (const char c : american(text) + " ") {
        if (c != ' ') {
            word += c;
        } else if (!word.empty()) {
            out.push_back(std::move(word));
            word.clear();
        }
    }
    return out;
}

// A tooltip of more than a few words.
void tipHere(const char* text) {
    if (ImGui::BeginTooltip()) {
        ImGui::PushTextWrapPos(360.0f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

// One row's room: 32 points from one to the next, and as much again under a card's last one as the drawing has.
class RowRoom {
public:
    RowRoom() {
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f);
        at_ = ImGui::GetCursorScreenPos();
        ImGui::BeginGroup();
    }
    ~RowRoom() {
        ImGui::EndGroup();
        const float end = std::max(ImGui::GetItemRectMax().y, at_.y + ImGui::GetFrameHeight()) + 6.0f;
        ImGui::SetCursorScreenPos(ImVec2(at_.x, end));
        ImGui::Dummy(ImVec2(0.0f, 0.0f));
        ImGui::SetCursorScreenPos(ImVec2(at_.x, end));
    }
    RowRoom(const RowRoom&) = delete;
    RowRoom& operator=(const RowRoom&) = delete;

private:
    ImVec2 at_;
};

} // namespace

// ---- every setting -----------------------------------------------------------------------------------------------------

using P = SettingsPanel;
const std::array<P::Entry, static_cast<std::size_t>(P::Item::Count)> P::kEntries{{
    {Item::Theme, Section::General, "Theme", nullptr, "appearance dark mode light mode colors system", "System follows macOS.", &P::theme, &P::hasSettings},
    {Item::TimelineTracks, Section::General, "Timeline tracks", nullptr, "track height density compact normal expanded size", "How tall the timeline's tracks are. A project can choose its own.", &P::timelineTracks, &P::hasSettings},
    {Item::SaveAutomatically, Section::General, "Save automatically", nullptr, "autosave saving backup", nullptr, &P::saveAutomatically, &P::hasSettings},
    {Item::SaveEvery, Section::General, "Every", "Save every", "autosave saving minutes interval", nullptr, &P::saveEvery, &P::hasSettings},
    {Item::UpdateAutomatically, Section::General, "Update automatically", nullptr, "updates new version download", "Asks GitHub once a day. A newer version installs when you quit, never during a show.", &P::updateAutomatically, &P::hasUpdates},
    {Item::Installed, Section::General, "Installed", "Installed version", "updates check newer release", nullptr, &P::installed, &P::hasUpdates},

    {Item::UseAgents, Section::Assistant, "Use agents", nullptr, "manual only ai off use claude use gemini artificial intelligence create", "Off, Create leaves the bar and new projects open in Inspect.", &P::useAgents, &P::hasSettings},
    {Item::RunsOn, Section::Assistant, "Runs on", "Assistant runs on", "claude gemini ai switch", nullptr, &P::runsOn, nullptr},
    {Item::Accounts, Section::Assistant, "Accounts", nullptr, "claude sign in sign out log in login email rename remove add", nullptr, &P::accountsShort, &P::claudeShown},
    {Item::ClaudeVersion, Section::Assistant, "Version", "Claude Code version", "installed", "The assistant runs the Claude Code installed on this Mac.", &P::claudeVersion, &P::claudeShown},
    {Item::ClaudePath, Section::Assistant, "Path", "Claude Code path", "program find check again", "Empty: found by itself.", &P::claudePath, &P::claudeShown},
    {Item::GoogleAccount, Section::Assistant, "Account", "Google account", "gemini sign in log in login", nullptr, &P::googleAccount, &P::geminiShown},
    {Item::AntigravityVersion, Section::Assistant, "Version", "Antigravity CLI version", "installed gemini agy", "Gemini runs through Google's own program, with your Google account.", &P::antigravityVersion, &P::geminiShown},
    {Item::AntigravityPath, Section::Assistant, "Path", "Antigravity CLI path", "program find check again gemini agy", "Empty: found by itself.", &P::antigravityPath, &P::geminiShown},

    {Item::Orchestrator, Section::Agents, "Orchestrator", nullptr, "agents model effort", "The one you talk to in Create. It can hand work to the agents below. A change applies to your next message.", &P::agentChoice<0>, &P::hasSettings},
    {Item::EngineAgent, Section::Agents, "Engine agent", nullptr, "agents model effort", "Builds and rewires the scene.", &P::agentChoice<1>, &P::hasSettings},
    {Item::ArtAgent, Section::Agents, "Art agent", nullptr, "agents model effort", "Makes 3D assets.", &P::agentChoice<2>, &P::hasSettings},
    {Item::Reviewer, Section::Agents, "Reviewer", nullptr, "agents model effort", "Looks at the pictures and says what is wrong with them.", &P::agentChoice<3>, &P::hasSettings},
    {Item::AgentsAtOnce, Section::Agents, "Agents at once", nullptr, "how many number limit usage allowance", "Each agent uses your allowance. A change takes effect with your next message after all running agents have finished.", &P::agentsAtOnce, &P::hasSettings},

    {Item::Folders, Section::Folders, "Folders to read", nullptr, "readable access permission downloads desktop add files assistant", "Nothing is ever written in these.", &P::foldersShort, &P::hasSettings},
    {Item::Videos, Section::Folders, "Go to", "Finished videos go to", "folder render output export", nullptr, &P::videos, &P::hasSettings},
    {Item::CleanUp, Section::Folders, "Clean up projects", nullptr, "clean-up cleanup automatically disk space storage old", nullptr, &P::cleanUp, &P::hasSettings},
    {Item::Keep, Section::Folders, "Keep", "How much to keep", "clean-up cleanup disk space storage least balanced more history", "Counts from the next clean-up.", &P::keep, &P::hasSettings},

    {Item::Quality, Section::LivePicture, "Quality", "Live quality", "auto ultra high medium low emergency slow fps performance", "When the GPU can't hold the target, Auto lowers the live picture step by step and raises it again once frames fit. Ultra to Emergency hold one level. A render is never changed.", &P::quality, &P::hasSettings},
    {Item::Target, Section::LivePicture, "Target", "Target frame rate", "fps slow smooth performance frames per second", "What Auto aims at. The display's refresh rate does not set this.", &P::target, &P::hasSettings},
    {Item::LowestSize, Section::LivePicture, "Lowest size", nullptr, "scale resolution slow fps sharp performance", "How far Auto may go. Below about 0.7x, thin shapes such as rings and wires break up into dots.", &P::lowestSize, &P::hasSettings},
    {Item::SmoothEdges, Section::LivePicture, "Smooth edges", nullptr, "anti-aliasing antialiasing anti aliasing fxaa jagged", "Smooths stair-stepped edges in the live picture. Renders use the project's own settings.", &P::smoothEdges, &P::hasSettings},
    {Item::ProjectionLogo, Section::LivePicture, "Show the AV Gen logo", "Show the AV Gen logo when projection starts", "projector opening intro splash start black fade", "When projection starts, the logo shows until the scene is ready. Off: black until then.", &P::projectionLogo, &P::hasSettings},
    {Item::PictureSize, Section::LivePicture, "Picture size", nullptr, "viewport canvas render scale sharp resolution slow fps performance", "The part of the viewport's pixels the world is drawn at. Below 1.00 it is faster and softer.", &P::pictureSize, &P::hasPicture},
    {Item::PauseWhileRendering, Section::LivePicture, "Pause while rendering", nullptr, "suspend viewport offline render faster", "While a render runs, the viewport keeps its last picture and the render gets the whole Mac.", &P::pauseWhileRendering, &P::hasSettings},

    {Item::Blender, Section::ArtPrograms, "Blender", nullptr, "path program 3d find", "Empty: looked for where it is usually installed.", &P::blender, &P::hasSettings},
    {Item::BlenderConnection, Section::ArtPrograms, "Blender connection", nullptr, "path program blender-mcp mcp find", "blender-mcp: the launcher inside its Python environment.", &P::blenderConnection, &P::hasSettings},
    {Item::Designer, Section::ArtPrograms, "Substance Designer", nullptr, "path program adobe 3d materials textures find", "Substance 3D Designer, the .app. Empty: looked for in Applications.", &P::designer, &P::hasSettings},
    {Item::Painter, Section::ArtPrograms, "Substance Painter", nullptr, "path program adobe 3d textures find", "Substance 3D Painter, the .app. Empty: looked for in Applications.", &P::painter, &P::hasSettings},
    {Item::MaterialLibrary, Section::ArtPrograms, "Folder", "Material library folder", "sbsar substance textures", "A folder of .sbsar materials you downloaded.", &P::materialLibrary, &P::hasSettings},
    {Item::MaterialCount, Section::ArtPrograms, "In it", "In the material library", "count sbsar substance", nullptr, &P::materialCount, &P::hasSettings},

    {Item::FilmReader, Section::FilmedTakes, "GEM-X", nullptr, "filmed takes video movement motion capture acting character", "Attach a video in Create and say what you do in it: the agents read your movement and put it on a character. Reading needs GEM-X, a separate program that is not part of AV Gen. It runs on this Mac with the network off.", &P::filmReader, &P::hasSettings},
    {Item::FilmNeeds, Section::FilmedTakes, "Needs", "GEM-X needs", "disk space storage time", nullptr, &P::filmNeeds, &P::hasSettings},
    {Item::FilmFolder, Section::FilmedTakes, "Folder", "GEM-X folder", "filmed takes install", "Outside any project. Delete the folder to remove GEM-X.", &P::filmFolder, &P::hasSettings},
    {Item::FilmLicences, Section::FilmedTakes, "Licenses", "GEM-X licenses", "license filmed takes sam nvidia apache", nullptr, &P::filmLicences, &P::hasSettings},
    {Item::FilmAgreed, Section::FilmedTakes, "", "Licenses agreed to", "license filmed takes gem-x", nullptr, &P::filmAgreed, &P::hasSettings},

    {Item::ToAnthropic, Section::Privacy, "What goes to Anthropic", nullptr, "privacy data claude sent training terms", nullptr, &P::toAnthropicShort, nullptr},
    {Item::Abilities, Section::Privacy, "What the assistant can do", nullptr, "privacy safety access scripts web read", nullptr, &P::abilitiesShort, nullptr},
    {Item::ToGoogle, Section::Privacy, "What goes to Google", nullptr, "privacy data gemini sent training terms telemetry", nullptr, &P::toGoogleShort, nullptr},
    {Item::SettingsFile, Section::Privacy, "Settings", "Settings folder", "privacy preferences kept stored file finder", nullptr, &P::settingsFileRow, nullptr},
    {Item::ClaudeSignIns, Section::Privacy, "Claude sign-ins", nullptr, "privacy password token kept stored", "Claude Code keeps each account's sign-in in that account's own folder. AV Gen never reads, stores or passes it.", &P::claudeSignIns, nullptr},
    {Item::GoogleSignIn, Section::Privacy, "Google sign-in", nullptr, "privacy password token kept stored gemini keychain", "Antigravity CLI keeps your sign-in in the macOS keychain, and its chats in the .gemini folder in your home folder.", &P::googleSignIn, nullptr},
}};

// ---- the window --------------------------------------------------------------------------------------------------------

void SettingsPanel::show(Section section) {
    section_ = section;
    find_[0] = '\0';
    findOpen_ = false;
    toTop_ = true;
}

void SettingsPanel::open(Section page, const char* card) {
    show(page);
    openCard_ = card;
}

void SettingsPanel::changed() {
    if (onChanged) {
        onChanged();
    }
}

void SettingsPanel::rowAs(const Entry& e, const char* name, bool marked) {
    const RowRoom room;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float column = narrow_ ? kNarrowNames : kNames;
    if (marked) { // the words that were looked for
        const std::string low = lower(name);
        for (const std::string& w : askedWords(find_.data())) {
            for (std::size_t i = low.find(w); i != std::string::npos; i = low.find(w, i + w.size())) {
                const float from = ImGui::CalcTextSize(name, name + i).x;
                const float wide = ImGui::CalcTextSize(name + i, name + i + w.size()).x;
                const float midY = at.y + ImGui::GetFrameHeight() * 0.5f;
                ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(at.x + from, midY - 9.0f), ImVec2(at.x + from + wide, midY + 9.0f),
                                                          ImGui::GetColorU32(palette().warning, 0.33f), 2.0f);
            }
        }
    }
    ImGui::PushID(static_cast<int>(e.item));
    (void)kit::formRow(name, -1.0f, column);
    if (e.tip != nullptr && ImGui::IsWindowHovered() && GImGui->MouseStationaryTimer > ImGui::GetStyle().HoverStationaryDelay &&
        ImGui::IsMouseHoveringRect(at, ImVec2(at.x + column, at.y + ImGui::GetFrameHeight()))) {
        tipHere(e.tip);
    }
    ImGui::BeginGroup();
    (this->*e.draw)();
    ImGui::EndGroup();
    ImGui::PopID();
}

void SettingsPanel::row(Item item) {
    const Entry& e = kEntries[static_cast<std::size_t>(item)];
    if (e.there == nullptr || (this->*e.there)()) {
        rowAs(e, e.name, false);
    }
}

bool SettingsPanel::matches(const Entry& e) const {
    if (e.there != nullptr && !(this->*e.there)()) {
        return false;
    }
    const std::string all = lower(std::string(e.found != nullptr ? e.found : e.name) + " " + e.words);
    const std::vector<std::string> asked = askedWords(find_.data());
    return !asked.empty() && std::ranges::all_of(asked, [&](const std::string& w) { return all.find(w) != std::string::npos; });
}

void SettingsPanel::draw(app::Engine& engine) {
    (void)engine;
    const kit::Metrics& m = kit::metrics();
    narrow_ = ImGui::GetContentRegionAvail().x < kNarrow;
    const float gapX = ImGui::GetStyle().ItemSpacing.x;
    if (!narrow_) {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 12.0f));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, 0);
        if (ImGui::BeginChild("settings-sections", ImVec2(kListWidth, 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding)) {
            drawList();
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar();
        const ImVec2 end = ImGui::GetItemRectMax();
        const float from = ImGui::GetItemRectMin().y;
        kit::divider(ImGui::GetWindowDrawList(), ImVec2(end.x, from), end.y - from, true);
        ImGui::SameLine(0.0f, 1.0f);
    }
    if (toTop_) {
        ImGui::SetNextWindowScroll(ImVec2(0.0f, 0.0f));
        toTop_ = false;
    }
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(m.pageMargin, m.pageTop));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, 0);
    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, 0);
    const bool shown = ImGui::BeginChild("settings-content", ImVec2(0.0f, 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar();
    if (shown) {
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gapX, m.itemSpacingY));
        if (narrow_) {
            drawTop();
        }
        if (!askedWords(find_.data()).empty()) {
            drawFound();
        } else {
            if (openCard_ != nullptr) {
                kit::setOpen(openCard_, true);
                openCard_ = nullptr;
            }
            switch (section_) {
            case Section::General: drawGeneral(); break;
            case Section::Assistant: drawAssistant(); break;
            case Section::Agents: drawAgents(); break;
            case Section::Folders: drawFolders(); break;
            case Section::LivePicture: drawLivePicture(); break;
            case Section::ArtPrograms: drawArtPrograms(); break;
            case Section::FilmedTakes: drawFilmedTakes(); break;
            case Section::Privacy: drawPrivacy(); break;
            case Section::Count: break;
            }
        }
        ImGui::PopStyleVar();
    }
    ImGui::EndChild();
}

void SettingsPanel::drawList() {
    const Palette& p = palette();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 2.0f));
    kit::searchBox("##find-setting", "Find a setting", find_.data(), find_.size(), -1.0f, true);
    ImGui::Dummy(ImVec2(0.0f, 6.0f));
    const bool looking = !askedWords(find_.data()).empty();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    for (int i = 0; i < static_cast<int>(Section::Count); ++i) {
        const Page& page = kPages[static_cast<std::size_t>(i)];
        const auto found = std::ranges::count_if(kEntries, [&](const Entry& e) { return e.page == static_cast<Section>(i) && matches(e); });
        const bool on = !looking && static_cast<int>(section_) == i;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const ImVec2 size(ImGui::GetContentRegionAvail().x, 32.0f);
        const ImVec2 end(at.x + size.x, at.y + size.y);
        if (ImGui::InvisibleButton(page.name, size, ImGuiButtonFlags_EnableNav)) {
            show(static_cast<Section>(i));
        }
        const bool hot = ImGui::IsItemHovered();
        if (on || hot) {
            dl->AddRectFilled(at, end, on ? p.picked : p.raised, 5.0f);
        }
        ImGui::RenderNavCursor(ImRect(at, end), ImGui::GetItemID());
        const ImU32 ink = on ? p.onPicked : looking && found == 0 ? p.textDisabled : hot ? p.text : p.textMuted;
        const float midY = at.y + 16.0f;
        kit::markAt(dl, ImVec2(at.x + 18.0f, midY), page.icon, ink, 15.0f);
        kit::textAt(dl, at.x + 36.0f, midY, page.name, ink);
        if (looking && found > 0) {
            const std::string n = std::to_string(found);
            kit::textAt(dl, end.x - 10.0f - ImGui::CalcTextSize(n.c_str()).x, midY, n, p.textMuted);
        }
    }
    ImGui::PopStyleVar();
}

void SettingsPanel::drawTop() {
    const float side = kit::metrics().pageButton;
    const float field = std::max(60.0f, ImGui::GetContentRegionAvail().x - side - ImGui::GetStyle().ItemSpacing.x);
    if (findOpen_ || find_[0] != '\0') {
        if (findFocus_) {
            ImGui::SetKeyboardFocusHere();
            findFocus_ = false;
        }
        kit::searchBox("##find-setting", "Find a setting", find_.data(), find_.size(), field, true);
        ImGui::SameLine();
        if (kit::iconButton("Stop looking", kit::icon::kClose, "Back to the pages", session::Gate::ok(), 0, ImVec2(side, side))) {
            find_[0] = '\0';
            findOpen_ = false;
        }
    } else {
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(9.0f, (side - kit::metrics().fontUi) * 0.5f));
        ImGui::SetNextItemWidth(field);
        const bool listed = kit::beginCombo("##settings-page", kPages[static_cast<std::size_t>(section_)].name);
        ImGui::PopStyleVar();
        if (listed) {
            for (int i = 0; i < static_cast<int>(Section::Count); ++i) {
                if (ImGui::Selectable(kPages[static_cast<std::size_t>(i)].name, static_cast<int>(section_) == i)) {
                    show(static_cast<Section>(i));
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        if (kit::iconButton("Find a setting", kit::icon::kSearch, "Find a setting", session::Gate::ok(), 0, ImVec2(side, side))) {
            findOpen_ = true;
            findFocus_ = true;
        }
    }
    ImGui::Dummy(ImVec2(0.0f, 4.0f));
}

void SettingsPanel::drawFound() {
    bool any = false;
    for (int i = 0; i < static_cast<int>(Section::Count); ++i) {
        const auto here = [&](const Entry& e) { return e.page == static_cast<Section>(i) && matches(e); };
        if (std::ranges::none_of(kEntries, here)) {
            continue;
        }
        any = true;
        kit::caption(kPages[static_cast<std::size_t>(i)].name);
        (void)kit::beginCard({.id = kPages[static_cast<std::size_t>(i)].name, .folds = false});
        for (const Entry& e : kEntries) {
            if (here(e)) {
                rowAs(e, e.found != nullptr ? e.found : e.name, true);
            }
        }
        kit::endCard();
        if (find_[0] == '\0') {
            return; // a row took the person to its page
        }
    }
    if (!any) {
        ImGui::Dummy(ImVec2(0.0f, 8.0f));
        kit::muted("Nothing found");
    }
}

// ---- General -----------------------------------------------------------------------------------------------------------

void SettingsPanel::drawGeneral() {
    (void)kit::beginCard({.id = "Appearance", .title = "Appearance", .folds = false});
    row(Item::Theme);
    row(Item::TimelineTracks);
    kit::endCard();
    (void)kit::beginCard({.id = "Saving", .title = "Saving", .folds = false});
    row(Item::SaveAutomatically);
    row(Item::SaveEvery);
    kit::endCard();
    if (hasUpdates()) {
        (void)kit::beginCard({.id = "Updates", .title = "Updates", .folds = false});
        row(Item::UpdateAutomatically);
        row(Item::Installed);
        kit::endCard();
    }
}

void SettingsPanel::theme() {
    static constexpr kit::Segment kThemes[] = {{.label = "System"}, {.label = "Dark"}, {.label = "Light"}};
    const int now = std::clamp(static_cast<int>(settings->appearance), 0, 2);
    if (const int to = kit::segmented("##appearance-theme", kThemes, 3, now); to >= 0 && to != now) {
        settings->appearance = static_cast<app::AppearanceTheme>(to);
        if (onAppearanceChanged) {
            onAppearanceChanged(settings->appearance);
        }
        changed();
    }
}

// ADR-3010: for projects that have not chosen their own.
void SettingsPanel::timelineTracks() {
    static constexpr const char* kNames[] = {"compact", "normal", "expanded"};
    static constexpr kit::Segment kTracks[] = {{.label = "Compact"}, {.label = "Normal"}, {.label = "Expanded"}};
    int now = 1;
    for (int i = 0; i < 3; ++i) {
        now = settings->timelineDensity == kNames[i] ? i : now;
    }
    if (const int to = kit::segmented("##timeline-density", kTracks, 3, now); to >= 0 && to != now) {
        settings->timelineDensity = kNames[to];
        changed();
    }
}

void SettingsPanel::saveAutomatically() {
    if (kit::check("##save-automatically", &settings->studio.autosave)) {
        changed();
    }
}

void SettingsPanel::saveEvery() {
    const kit::MonoScope mono;
    ImGui::SetNextItemWidth(96.0f);
    if (ImGui::DragInt("##autosave-minutes", &settings->studio.autosaveMinutes, 0.1f, 1, 60, "%d min", ImGuiSliderFlags_AlwaysClamp)) {
        settings->studio.autosaveMinutes = std::clamp(settings->studio.autosaveMinutes, 1, 60);
        changed();
    }
}

void SettingsPanel::updateAutomatically() {
    bool automatic = settings->studio.updates.automatic;
    ImGui::BeginDisabled(!updatesPossible || !updatesPossible());
    if (kit::check("##update-automatically", &automatic) && onAutomaticUpdates) {
        onAutomaticUpdates(automatic);
    }
    ImGui::EndDisabled();
}

void SettingsPanel::installed() {
    const std::string state = updateStatus();
    const session::Gate gate = updatesPossible && updatesPossible() ? session::Gate::ok()
                                                                    : session::Gate{session::GateState::Disabled, state, {}};
    if (!version.empty()) {
        say(version);
        ImGui::SameLine();
    }
    if (sayAnd(state, palette().textMuted, "Check now", {}, gate) && onCheckForUpdates) {
        onCheckForUpdates();
    }
}

// ---- Folders and files -------------------------------------------------------------------------------------------------

void SettingsPanel::drawFolders() {
    if (settings == nullptr) {
        return;
    }
    (void)kit::beginCard({.id = "Folders", .title = "Folders the assistant may read", .folds = false});
    folderList();
    kit::endCard();
    (void)kit::beginCard({.id = "Videos", .title = "Finished videos", .folds = false});
    row(Item::Videos);
    kit::endCard();
    (void)kit::beginCard({.id = "Clean-up", .title = "Clean-up", .folds = false});
    row(Item::CleanUp);
    row(Item::Keep);
    kit::endCard();
}

// Each folder, everything under it included. The orchestrator and the engine agent may list, search and read here; nothing is
// ever written. A folder that can't be read right now says so.
void SettingsPanel::folderList() {
    const Palette& p = palette();
    const kit::Metrics& m = kit::metrics();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    bool first = true;
    // True when its cross was pressed.
    const auto line = [&](const std::string& path, const std::string& note, ImU32 noteColour, const std::string& why, bool removable) {
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        const float midY = at.y + 16.0f;
        if (!first) {
            dl->AddLine(at, ImVec2(at.x + width, at.y), ImGui::GetColorU32(p.line));
        }
        first = false;
        kit::markAt(dl, ImVec2(at.x + 8.0f, midY), kit::icon::kFolder, ImGui::GetColorU32(p.textMuted), 15.0f);
        const float cross = removable ? m.valueAction + 6.0f : 0.0f;
        const float noteWidth = note.empty() ? 0.0f : ImGui::CalcTextSize(note.c_str()).x;
        const float top = midY - ImGui::GetFrameHeight() * 0.5f;
        ImGui::SetCursorScreenPos(ImVec2(at.x + 25.0f, top));
        say(path, 0, std::max(40.0f, width - 25.0f - cross - noteWidth - 12.0f));
        if (!note.empty()) {
            ImGui::SetCursorScreenPos(ImVec2(at.x + width - cross - noteWidth, top));
            say(note, noteColour, noteWidth + 1.0f);
            if (!why.empty() && ImGui::IsItemHovered()) {
                tipHere(why.c_str());
            }
        }
        bool gone = false;
        if (removable) {
            ImGui::SetCursorScreenPos(ImVec2(at.x + width - m.valueAction, midY - m.valueAction * 0.5f));
            gone = kit::iconButton("Remove", kit::icon::kClose, "Remove", session::Gate::ok(), p.textMuted);
        }
        ImGui::SetCursorScreenPos(at);
        ImGui::Dummy(ImVec2(width, 32.0f - ImGui::GetStyle().ItemSpacing.y));
        return gone;
    };
    line("The open project", "Always", p.textMuted, {}, false);
    std::vector<std::string>& folders = settings->claude.readableFolders;
    std::optional<std::size_t> gone;
    for (std::size_t i = 0; i < folders.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        const std::string why = readableFolderProblem ? readableFolderProblem(folders[i]) : std::string{};
        std::string note;
        if (!why.empty()) {
            std::error_code ec;
            note = std::filesystem::exists(fullPath(folders[i]), ec) ? "Can't be read" : "Not found";
        }
        if (line(folders[i], note, p.warning, why, true)) {
            gone = i;
        }
        ImGui::PopID();
    }
    if (gone) {
        folders.erase(folders.begin() + static_cast<std::ptrdiff_t>(*gone));
        foldersError_.clear();
        changed();
    }
    // The one other folder of the person's the agents take from (ADR-3449). It is set, changed and cleared in Art programs.
    if (const std::string& library = settings->claude.agents.materialLibrary; !library.empty()) {
        line(shortPath(library), "Material library", p.textMuted, {}, false);
    }
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    addFolder();
    if (!foldersError_.empty()) {
        kit::cardNote(kit::Tone::Bad, foldersError_);
    }
}

void SettingsPanel::addFolder() {
    namespace cl = app::claude;
    const session::Gate gate = settings->claude.readableFolders.size() < cl::kReadableFoldersMax
                                   ? session::Gate::ok()
                                   : session::Gate{session::GateState::Disabled, fmt::format("{} folders is the most.", cl::kReadableFoldersMax), {}};
    if (!kit::button("Add a folder...", {}, gate) || !pickFolder) {
        return;
    }
    pickFolder([this](std::string chosen) {
        if (chosen.empty() || settings == nullptr) {
            return; // cancelled
        }
        while (chosen.size() > 1 && chosen.back() == '/') {
            chosen.pop_back();
        }
        const std::string entry = shortPath(chosen); // "~/...", so the setting reads the same on any account
        std::string why;
        if (!cl::validFolderEntry(entry)) {
            why = "That is not a folder path.";
        } else if (cl::looksLikeCredential(entry)) {
            why = "That folder's name looks like a key or token, which AV Gen never stores. Rename the folder.";
        } else if (readableFolderProblem) {
            why = readableFolderProblem(entry);
        }
        foldersError_ = why;
        std::vector<std::string>& list = settings->claude.readableFolders;
        if (why.empty() && std::find(list.begin(), list.end(), entry) == list.end()) {
            list.push_back(entry);
            changed();
        }
    });
}

void SettingsPanel::foldersShort() {
    const std::size_t more = settings->claude.readableFolders.size() + (settings->claude.agents.materialLibrary.empty() ? 0 : 1);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float x = ImGui::GetCurrentWindow()->WorkRect.Max.x - kit::buttonSize("Add a folder...").x;
    say(more == 0 ? std::string("The open project") : fmt::format("The open project and {} more", more), 0, std::max(1.0f, x - at.x - 8.0f));
    ImGui::SameLine();
    ImGui::SetCursorScreenPos(ImVec2(x, at.y));
    addFolder();
    if (!foldersError_.empty()) {
        kit::cardNote(kit::Tone::Bad, foldersError_);
    }
}

void SettingsPanel::videos() {
    std::string& folder = settings->studio.videosFolder;
    const auto set = [this](std::string to) {
        settings->studio.videosFolder = std::move(to);
        changed();
    };
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float right = ImGui::GetCurrentWindow()->WorkRect.Max.x;
    const float back = folder.empty() ? 0.0f : kit::buttonSize("Keep in the project").x + ImGui::GetStyle().ItemSpacing.x;
    say(folder.empty() ? std::string("Inside the project") : shortPath(folder), 0,
        std::max(40.0f, right - at.x - back - kit::buttonSize("Choose...").x - 12.0f));
    ImGui::SameLine();
    ImGui::SetCursorScreenPos(ImVec2(right - back - kit::buttonSize("Choose...").x, at.y));
    if (!folder.empty()) {
        if (kit::button("Keep in the project")) {
            set({});
        }
        ImGui::SameLine();
    }
    if (kit::button("Choose...", {}, pickFolder ? session::Gate::ok() : session::Gate{session::GateState::Disabled, "", {}})) {
        pickFolder([set](std::string chosen) {
            if (!chosen.empty()) {
                set(std::move(chosen));
            }
        });
    }
}

// ADR-3385.
void SettingsPanel::cleanUp() {
    if (kit::check("##clean-up", &settings->studio.cleanup)) {
        changed();
    }
    if (settings->studio.cleanup && !cleanupPaused.empty()) {
        kit::cardNote(kit::Tone::Warning, cleanupPaused);
    }
}

void SettingsPanel::keep() {
    static constexpr const char* kStops[] = {"Least", "Balanced", "More"};
    int now = std::clamp(static_cast<int>(settings->studio.cleanupKeep), 0, 2);
    ImGui::BeginDisabled(!settings->studio.cleanup);
    ImGui::SetNextItemWidth(-1.0f);
    if (kit::stops("##cleanup-keep", &now, kStops)) {
        settings->studio.cleanupKeep = static_cast<app::cleanup::Level>(now);
        changed();
    }
    ImGui::EndDisabled();
}

// ---- Live picture ------------------------------------------------------------------------------------------------------

void SettingsPanel::drawLivePicture() {
    if (settings != nullptr) {
        (void)kit::beginCard({.id = "Live quality", .title = "Live quality", .state = {.text = liveNow ? liveNow() : std::string{}}, .folds = false});
        row(Item::Quality);
        row(Item::Target);
        row(Item::LowestSize);
        row(Item::SmoothEdges);
        kit::endCard();
    }
    (void)kit::beginCard({.id = "Viewport", .title = "Viewport", .folds = false});
    row(Item::PictureSize);
    row(Item::PauseWhileRendering);
    kit::endCard();
    if (settings != nullptr) {
        (void)kit::beginCard({.id = "Projection", .title = "Projection", .folds = false}); // ADR-3459
        row(Item::ProjectionLogo);
        kit::endCard();
    }
}

// ADR-1080/1083: the same two choices Perform shows, kept in the same settings.
void SettingsPanel::quality() {
    const std::optional<app::LiveQualityLevel> now = settings->liveQualityPinned;
    ImGui::SetNextItemWidth(-1.0f);
    if (!kit::beginCombo("##live-quality", now ? app::liveQualityLevelName(*now) : "Auto")) {
        return;
    }
    if (ImGui::Selectable("Auto", !now)) {
        settings->liveQualityPinned.reset();
        changed();
    }
    for (std::size_t i = 0; i < app::kLiveQualityLevels; ++i) {
        const auto level = static_cast<app::LiveQualityLevel>(i);
        if (ImGui::Selectable(app::liveQualityLevelName(level), now == level)) {
            settings->liveQualityPinned = level;
            changed();
        }
    }
    ImGui::EndCombo();
}

void SettingsPanel::target() {
    ImGui::SetNextItemWidth(-1.0f);
    if (!kit::beginCombo("##live-target", fmt::format("{} fps", settings->liveTargetFps))) {
        return;
    }
    for (const int fps : app::kLiveTargetChoices) {
        if (ImGui::Selectable(fmt::format("{} fps", fps).c_str(), fps == settings->liveTargetFps)) {
            settings->liveTargetFps = fps;
            changed();
        }
    }
    ImGui::EndCombo();
}

// ADR-1024/1083. The ladder's own sizes, so the choice is one it can hold.
void SettingsPanel::lowestSize() {
    ImGui::BeginDisabled(settings->liveQualityPinned.has_value());
    ImGui::SetNextItemWidth(-1.0f);
    if (kit::beginCombo("##adaptive-canvas-floor", fmt::format("{:.2f}x", settings->adaptiveCanvasFloor))) {
        for (const float choice : app::kLiveScaleFloorChoices) {
            if (ImGui::Selectable(fmt::format("{:.2f}x", choice).c_str(), std::abs(choice - settings->adaptiveCanvasFloor) < 1e-3f)) {
                settings->adaptiveCanvasFloor = choice;
                changed();
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
}

void SettingsPanel::smoothEdges() {
    if (kit::check("##live-antialias", &settings->liveAntialias)) {
        changed();
    }
}

void SettingsPanel::projectionLogo() {
    if (kit::check("##projection-logo", &settings->projection.showLogo)) {
        changed();
    }
}

void SettingsPanel::pictureSize() {
    float size = *canvasRenderScale;
    ImGui::SetNextItemWidth(-1.0f);
    if (kit::slider("##canvas-render-scale", &size, 0.25f, 1.0f, "%.2f")) {
        *canvasRenderScale = size;
        if (settings != nullptr) {
            settings->canvasRenderScale = size;
        }
        changed();
    }
}

// ADR-364: how this person works on this Mac, and not what the piece is.
void SettingsPanel::pauseWhileRendering() {
    if (kit::check("##suspend-viewport-during-render", &settings->suspendViewportDuringRender)) {
        changed();
    }
}

// ---- Art programs ------------------------------------------------------------------------------------------------------

void SettingsPanel::drawArtPrograms() {
    if (settings == nullptr) {
        return;
    }
    (void)kit::beginCard({.id = "Programs", .title = "Programs the art agent may use", .folds = false});
    row(Item::Blender);
    row(Item::BlenderConnection);
    row(Item::Designer);
    row(Item::Painter);
    for (const ArtAppNote& a : artApps_) {
        // Blender is the art agent's own: why it can't run is always said. Another one only when it is there, for a missing
        // optional one is the person's choice.
        if (!a.available && (a.installed || a.app == "blender")) {
            kit::cardNote(kit::Tone::Warning, "The art agent has no " + a.title + " tools: " + a.reason);
        } else if (a.available && a.app != "blender" && a.app != "designer" && a.app != "painter") {
            const RowRoom room;
            (void)kit::formRow(a.title, -1.0f, narrow_ ? kNarrowNames : kNames);
            say("Found", palette().textMuted);
        }
    }
    kit::endCard();
    (void)kit::beginCard({.id = "Library", .title = "Material library", .folds = false});
    row(Item::MaterialLibrary);
    row(Item::MaterialCount);
    kit::endCard();
}

void SettingsPanel::seedArtPaths() {
    const app::claude::AgentSettings& a = settings->claude.agents; // where these have always been kept
    if (!artPathsSeeded_) {
        blenderPath_ = shortPath(a.blender);
        blenderMcpPath_ = shortPath(a.blenderMcp);
        designerPath_ = shortPath(a.designer);
        painterPath_ = shortPath(a.painter);
        materialLibraryPath_ = shortPath(a.materialLibrary);
        artPathsSeeded_ = true;
    }
}

void SettingsPanel::artPath(const char* id, std::string& shown, const char* app) {
    seedArtPaths();
    room(shown, 1024);
    if (ImGui::GetFrameCount() != artAppsFrame_) {
        artAppsFrame_ = ImGui::GetFrameCount();
        artApps_ = artAppNotes ? artAppNotes() : std::vector<ArtAppNote>{};
    }
    // Whether it is there: nothing while that is not known.
    const std::string_view which(app);
    const auto at = std::ranges::find_if(artApps_, [&](const ArtAppNote& n) { return n.app == (which == "blender-mcp" ? "blender" : which); });
    std::string word;
    bool there = false;
    if (at != artApps_.end()) {
        if (which != "blender-mcp") {
            there = at->installed || at->available;
            word = there ? "Found" : "Not found";
        } else if (at->available || at->installed) {
            there = at->available || at->reason.find("blender-mcp") == std::string::npos;
            word = there ? "Found" : "Not found";
        }
    }
    const float wide = ImGui::CalcTextSize("Not found").x + ImGui::GetStyle().ItemSpacing.x;
    ImGui::SetNextItemWidth(std::max(60.0f, ImGui::GetContentRegionAvail().x - wide));
    ImGui::InputTextWithHint(id, "Found automatically", shown.data(), shown.size());
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        saveArtPaths();
    }
    if (!word.empty()) {
        ImGui::SameLine();
        say(word, there ? palette().textMuted : palette().warning);
    }
    if (!artError_.empty() && !pathProblem(fullPath(typed(shown))).empty()) {
        kit::cardNote(kit::Tone::Bad, artError_);
    }
}

// A full path or nothing: the settings reader drops anything else.
void SettingsPanel::saveArtPaths() {
    app::claude::AgentSettings& a = settings->claude.agents;
    const std::array<std::pair<const std::string*, std::string*>, 5> all{{{&blenderPath_, &a.blender},
                                                                          {&blenderMcpPath_, &a.blenderMcp},
                                                                          {&designerPath_, &a.designer},
                                                                          {&painterPath_, &a.painter},
                                                                          {&materialLibraryPath_, &a.materialLibrary}}};
    artError_.clear();
    for (const auto& [shown, saved] : all) {
        if (artError_.empty()) {
            artError_ = pathProblem(fullPath(typed(*shown)));
        }
    }
    if (!artError_.empty()) {
        return;
    }
    for (const auto& [shown, saved] : all) {
        *saved = fullPath(typed(*shown));
    }
    changed();
}

void SettingsPanel::blender() { artPath("##blender-path", blenderPath_, "blender"); }
void SettingsPanel::blenderConnection() { artPath("##blender-mcp-path", blenderMcpPath_, "blender-mcp"); }
void SettingsPanel::designer() { artPath("##designer-path", designerPath_, "designer"); }
void SettingsPanel::painter() { artPath("##painter-path", painterPath_, "painter"); }

void SettingsPanel::materialLibrary() {
    seedArtPaths();
    room(materialLibraryPath_, 1024);
    bool pressed = false;
    if (fieldAnd("##material-library", "None", materialLibraryPath_, "Choose...", pressed)) {
        saveArtPaths();
    }
    if (!artError_.empty() && !pathProblem(fullPath(typed(materialLibraryPath_))).empty()) {
        kit::cardNote(kit::Tone::Bad, artError_);
    }
    if (pressed && pickFolder) {
        pickFolder([this](std::string chosen) {
            if (chosen.empty() || settings == nullptr || chosen.front() != '/') {
                return; // cancelled
            }
            while (chosen.size() > 1 && chosen.back() == '/') {
                chosen.pop_back();
            }
            materialLibraryPath_ = shortPath(chosen);
            settings->claude.agents.materialLibrary = chosen;
            changed();
        });
    }
}

// What the folder holds, or that it is not there; read again every couple of seconds so a download shows up.
void SettingsPanel::materialCount() {
    seedArtPaths();
    const std::string folder = fullPath(typed(materialLibraryPath_));
    const double now = ImGui::GetTime();
    if (folder != libraryNoteFor_ || now - libraryNoteAt_ > 2.0) {
        libraryNoteFor_ = folder;
        libraryNoteAt_ = now;
        const int n = folder.empty() || !materialLibraryCount ? 0 : materialLibraryCount(folder);
        libraryNoteFound_ = folder.empty() || n >= 0;
        libraryNote_ = folder.empty() ? std::string("No folder chosen")
                       : n < 0        ? std::string("Folder not found")
                       : n == 0       ? std::string("No materials")
                                      : fmt::format("{} material{}", n, n == 1 ? "" : "s");
    }
    say(libraryNote_, folder.empty() ? palette().textMuted : libraryNoteFound_ ? 0 : palette().warning);
}

// ---- Filmed takes ------------------------------------------------------------------------------------------------------

void SettingsPanel::poll() {
    if (filmTaken_ || settings == nullptr) {
        return;
    }
    const footage::InstallState s = filmInstaller_.state();
    if (s.stage != footage::InstallState::Stage::Done) {
        return;
    }
    filmTaken_ = true; // whole and agreed to: from here on the agents may use it
    settings->claude.agents.filmReader = s.folder.string();
    settings->claude.agents.filmReaderAgreed = true;
    filmCheckedAt_ = -100.0;
    changed();
}

void SettingsPanel::checkFilm() {
    const app::claude::AgentSettings& a = settings->claude.agents;
    if (!filmSeeded_) {
        filmFolder_ = shortPath(a.filmReader);
        filmAgreed_ = a.filmReaderAgreed;
        filmSeeded_ = true;
    }
    room(filmFolder_, 1024);
    if (const double now = ImGui::GetTime(); now - filmCheckedAt_ > 2.0) { // whether it is still there
        filmCheckedAt_ = now;
        const footage::ReaderCheck c = a.filmReader.empty() || !a.filmReaderAgreed ? footage::ReaderCheck{} : footage::checkReader(a.filmReader, false);
        filmReady_ = c.ready;
        filmProblem_ = c.problems.empty() ? std::string{} : c.problems.front();
    }
}

void SettingsPanel::drawFilmedTakes() {
    if (settings == nullptr) {
        return;
    }
    checkFilm();
    const app::claude::AgentSettings& a = settings->claude.agents;
    const bool partly = !filmReady_ && !a.filmReader.empty() && a.filmReaderAgreed;
    (void)kit::beginCard({.id = "Reading", .title = "Reading filmed takes",
                          .state = {.text = filmReady_ ? "Ready" : partly ? "Not complete" : "Not set up",
                                    .tone = partly ? kit::Tone::Warning : kit::Tone::Muted,
                                    .dot = filmReady_ ? 1 : -1},
                          .folds = false});
    row(Item::FilmReader);
    row(Item::FilmNeeds);
    row(Item::FilmFolder);
    row(Item::FilmLicences);
    row(Item::FilmAgreed);
    filmButtons();
    kit::endCard();
    if (kit::beginCard({.id = "Asks", .title = "What the licenses ask of you", .startsOpen = false})) {
        kit::muted(footage::licencesText(), true);
    }
    kit::endCard();
}

void SettingsPanel::filmReader() {
    checkFilm();
    const app::claude::AgentSettings& a = settings->claude.agents;
    say(filmReady_ ? std::string("Installed") : !a.filmReader.empty() && a.filmReaderAgreed ? filmProblem_ : std::string("Not installed"));
}

void SettingsPanel::filmNeeds() { say(fmt::format("About {:.0f} GB. A minute for each second of video.", footage::kInstallGigabytes)); }

void SettingsPanel::filmFolder() {
    checkFilm();
    room(filmFolder_, 1024);
    const bool running = filmInstaller_.state().stage == footage::InstallState::Stage::Running;
    bool pressed = false;
    ImGui::BeginDisabled(running);
    (void)fieldAnd("##film-folder", "Where to install it, or where it already is", filmFolder_, "Choose...", pressed);
    ImGui::EndDisabled();
    if (pressed && pickFolder) {
        pickFolder([this](std::string chosen) {
            if (!chosen.empty() && chosen.front() == '/') {
                filmFolder_ = shortPath(chosen);
            }
        });
    }
}

void SettingsPanel::filmLicences() {
    static constexpr std::pair<const char*, const char*> kLicences[] = {
        {"SAM", "https://github.com/facebookresearch/sam-3d-body/blob/main/LICENSE"},
        {"NVIDIA Open Model", "https://www.nvidia.com/en-us/agreements/enterprise-software/nvidia-open-model-license/"},
        {"Apache 2.0", "https://github.com/NVlabs/GEM-X/blob/main/LICENSE"}};
    bool first = true;
    for (const auto& [name, url] : kLicences) {
        const kit::ButtonLook look{.kind = kit::ButtonKind::Quiet, .icon = kit::icon::kWeb, .tooltip = url};
        if (!first) {
            kit::flow(kit::buttonSize(name, look).x);
        }
        first = false;
        if (kit::button(name, look) && openUrl) {
            openUrl(url);
        }
    }
}

void SettingsPanel::filmAgreed() {
    checkFilm();
    app::claude::AgentSettings& a = settings->claude.agents;
    ImGui::BeginDisabled(filmInstaller_.state().stage == footage::InstallState::Stage::Running);
    if (kit::check("I have read the licenses and agree to them", &filmAgreed_) && !filmAgreed_ && a.filmReaderAgreed) {
        a.filmReaderAgreed = false; // taken back: the agents stop using it at once
        filmCheckedAt_ = -100.0;
        changed();
    }
    ImGui::EndDisabled();
}

void SettingsPanel::filmButtons() {
    using Stage = footage::InstallState::Stage;
    const footage::InstallState s = filmInstaller_.state();
    const bool running = s.stage == Stage::Running;
    const std::string folder = fullPath(typed(filmFolder_));
    const char* why = running                                                                        ? "It is being installed."
                      : folder.empty() || folder.front() != '/'                                      ? "Choose a folder first."
                      : !filmAgreed_                                                                 ? "Read the licenses and agree to them first."
                      : filmReady_ && folder == settings->claude.agents.filmReader                   ? "It is installed."
                                                                                                     : nullptr;
    const session::Gate gate = why == nullptr ? session::Gate::ok() : session::Gate{session::GateState::Disabled, why, {}};
    if (kit::button("Install", {}, gate)) {
        filmTaken_ = false;
        filmInstaller_.install(folder, filmAgreed_);
    }
    ImGui::SameLine();
    if (kit::button("Use one I have", {}, gate)) {
        filmTaken_ = false;
        filmInstaller_.check(folder, filmAgreed_);
    }
    ImGui::SameLine();
    if (kit::button("Stop", {}, running ? session::Gate::ok() : session::Gate{session::GateState::Disabled, "", {}})) {
        filmInstaller_.stop();
    }
    if (running) {
        ImGui::SetNextItemWidth(-1.0f);
        kit::meter(static_cast<float>(s.progress), fmt::format("{:.0f}%", s.progress * 100.0), palette().processing);
        say(s.doing, palette().textMuted);
    } else if (s.stage == Stage::Stopped) {
        kit::cardNote(kit::Tone::Muted, "Stopped. What arrived is kept; Install goes on from there.");
    } else if (s.stage == Stage::Failed) {
        kit::cardNote(kit::Tone::Bad, s.message);
    }
}

// ---- Privacy -----------------------------------------------------------------------------------------------------------

void SettingsPanel::drawPrivacy() {
    noticeCards();
    (void)kit::beginCard({.id = "Kept", .title = "Where things are kept", .folds = false});
    row(Item::SettingsFile);
    row(Item::ClaudeSignIns);
    row(Item::GoogleSignIn);
    kit::endCard();
}

// ADR-3424. Nothing here is agreed to or switches anything: a person agreed in the installer. What goes to the assistant in
// use is open and first.
void SettingsPanel::noticeCards() {
    namespace an = ui::anthropic;
    const bool google = geminiInUse();
    const auto does = [](std::string_view heading) { // the part of Google's notice that is about what Gemini does here
        return heading == "Folders it can read" || heading == "Changes it makes" || heading == "Scripts" || heading == "The web";
    };
    const auto link = [this](const char* label, const char* url, bool first) {
        const kit::ButtonLook look{.icon = kit::icon::kWeb, .tooltip = url};
        if (!first) {
            kit::flow(kit::buttonSize(label, look).x);
        }
        if (kit::button(label, look) && openUrl) {
            openUrl(url);
        }
    };
    const auto anthropic = [&] {
        if (kit::beginCard({.id = "Anthropic", .title = an::kSentTitle, .state = {.text = google ? "Claude is not in use" : ""}, .startsOpen = !google})) {
            for (const auto& [heading, words] : an::sentText()) {
                passage(heading, words);
            }
            link("Privacy settings", an::kPrivacyUrl, true);
            link("Anthropic's terms", an::kConsumerTermsUrl, false);
            link("Terms for organizations", an::kCommercialTermsUrl, false);
        }
        kit::endCard();
    };
    const auto toGoogle = [&] {
        if (kit::beginCard({.id = "Google", .title = "What goes to Google", .state = {.text = google ? "" : "Gemini is not in use"}, .startsOpen = google})) {
            for (const auto& [heading, words] : app::gemini::noticeText()) {
                if (!does(heading)) {
                    passage(heading, words);
                }
            }
            link("Google's terms", app::gemini::kTermsUrl, true);
        }
        kit::endCard();
    };
    google ? toGoogle() : anthropic();
    if (kit::beginCard({.id = "Abilities", .title = an::kAbilitiesTitle, .startsOpen = false})) {
        for (const auto& [heading, words] : google ? app::gemini::noticeText() : an::abilitiesText()) {
            if (!google || does(heading)) {
                passage(heading, words);
            }
        }
    }
    kit::endCard();
    google ? anthropic() : toGoogle();
}

void SettingsPanel::toAnthropicShort() {
    if (kit::button("Show")) {
        open(Section::Privacy, "Anthropic");
    }
}
void SettingsPanel::abilitiesShort() {
    if (kit::button("Show")) {
        open(Section::Privacy, "Abilities");
    }
}
void SettingsPanel::toGoogleShort() {
    if (kit::button("Show")) {
        open(Section::Privacy, "Google");
    }
}

void SettingsPanel::settingsFileRow() {
    if (settingsFile.empty()) {
        say("This session has no preferences folder, so settings are not saved.", palette().textMuted);
        return;
    }
    if (sayAnd(shortPath(std::filesystem::path(settingsFile).parent_path().string()), palette().textMuted, "Show in Finder",
               {.kind = kit::ButtonKind::Quiet}) &&
        showInFinder) {
        showInFinder(settingsFile);
    }
}
void SettingsPanel::claudeSignIns() { say("With Claude Code. AV Gen never reads them."); }
void SettingsPanel::googleSignIn() { say("In the macOS keychain. AV Gen never reads it."); }

} // namespace avgen::ui
